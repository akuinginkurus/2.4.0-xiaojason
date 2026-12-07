#include "audio_service.h"
#include <new>
#include <memory>
#include <esp_log.h>
#include <esp_system.h>
#include <cstring>
#include "text_input_server.h"
#include <atomic>
#include <esp_timer.h>
#include <esp_heap_caps.h>

// ---- Diagnostik suara patah-patah (hanya penghitung, ringan; dicetak dari OpusCodecTask) ----
namespace {
std::atomic<uint32_t> g_diag_rx_total{0};        // paket audio masuk ke antrean decode
std::atomic<uint32_t> g_diag_rx_gap_count{0};    // jeda > 150 ms antar paket masuk (dalam 2 s)
std::atomic<uint32_t> g_diag_rx_gap_max_ms{0};
std::atomic<uint32_t> g_diag_drop_full{0};       // paket dibuang karena antrean decode penuh
std::atomic<uint32_t> g_diag_late_count{0};      // output menunggu data > 150 ms (celah suara)
std::atomic<uint32_t> g_diag_late_max_ms{0};
std::atomic<int64_t>  g_diag_last_rx_us{0};
std::atomic<int64_t>  g_diag_last_out_us{0};
std::atomic<uint32_t> g_diag_decode_fail{0};
constexpr int64_t kDiagGapUs = 150 * 1000;       // jeda dianggap "terdengar"
constexpr int64_t kDiagStreamBreakUs = 2000000;  // jeda > 2 s = stream baru, diabaikan
}  // namespace

#define RATE_CVT_CFG(_src_rate, _dest_rate, _channel)        \
    (esp_ae_rate_cvt_cfg_t)                                  \
    {                                                        \
        .src_rate        = (uint32_t)(_src_rate),            \
        .dest_rate       = (uint32_t)(_dest_rate),           \
        .channel         = (uint8_t)(_channel),              \
        .bits_per_sample = ESP_AUDIO_BIT16,                  \
        .complexity      = 2,                                \
        .perf_type       = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,  \
    }

#define OPUS_DEC_CFG(_sample_rate, _frame_duration_ms)                                              \
    (esp_opus_dec_cfg_t)                                                                            \
    {                                                                                               \
        .sample_rate    = (uint32_t)(_sample_rate),                                                 \
        .channel        = ESP_AUDIO_MONO,                                                           \
        .frame_duration = (esp_opus_dec_frame_duration_t)AS_OPUS_GET_FRAME_DRU_ENUM(_frame_duration_ms), \
        .self_delimited = false,                                                                    \
    }

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
#include "engines/afe_audio_engine.h"
#else
#include "engines/lite_audio_engine.h"
#endif

#define TAG "AudioService"

namespace {

// Buffer decode dipakai ulang tiap frame (hanya dipakai task opus_codec).
std::vector<int16_t> g_decode_scratch;

// Pool AudioTask bekas: task yang sudah selesai diputar dipakai lagi untuk
// frame berikutnya, sehingga tidak ada alokasi ~3 KB per frame. RAM internal C3
// terfragmentasi saat streaming; alokasi besar berulang itu yang gagal dan
// membuat frame dibuang (suara patah-patah). Dilindungi audio_queue_mutex_.
// Kapasitas vektor di-reserve saat Start() sehingga push_back tidak alokasi.
std::vector<std::unique_ptr<AudioTask>> g_spare_tasks;
constexpr size_t kMaxSpareTasks = 3;

}  // namespace

// ---------------------------------------------------------------------------
// Music mode (YouTube streaming on ESP32-C3)
// While a song is streaming, the wake word / audio engine (~30 KB of internal SRAM)
// is released so the HTTP stream + Opus decoder have enough heap. It is rebuilt on
// demand (InitializeAudioEngine) once music mode is switched off again.
// ---------------------------------------------------------------------------
static std::mutex g_engine_mutex;
static volatile bool g_music_mode = false;

void AudioServiceSetMusicMode(bool on) {
    // Server ketik memakai +-7 KB RAM internal. Saat lagu distreaming RAM
    // sangat tipis, jadi server dimatikan selama musik dan dinyalakan lagi sesudahnya.
    if (on) {
        TextInputServer::GetInstance().Stop();
    }
    g_music_mode = on;
    if (!on) {
        TextInputServer::GetInstance().Start();
    }
}

AudioService::AudioService() {
    event_group_ = xEventGroupCreate();
}

AudioService::~AudioService() {
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
    if (opus_encoder_ != nullptr) {
        esp_opus_enc_close(opus_encoder_);
    }
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
    }
    if (input_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(input_resampler_);
    }
    if (output_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(output_resampler_);
    }
}

void AudioService::Initialize(AudioCodec* codec) {
    codec_ = codec;
    codec_->Start();

    esp_opus_dec_cfg_t opus_dec_cfg = OPUS_DEC_CFG(codec->output_sample_rate(), OPUS_FRAME_DURATION_MS);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio decoder, error code: %d", ret);
    } else {
        decoder_sample_rate_ = codec->output_sample_rate();
        decoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        decoder_frame_size_ = decoder_sample_rate_ / 1000 * OPUS_FRAME_DURATION_MS;
    }

    esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
    ret = esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t), &opus_encoder_);
    if (opus_encoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio encoder, error code: %d", ret);
    } else {
        encoder_sample_rate_ = 16000;
        encoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        esp_opus_enc_get_frame_size(opus_encoder_, &encoder_frame_size_, &encoder_outbuf_size_);
        encoder_frame_size_ = encoder_frame_size_ / sizeof(int16_t);
    }

    if (codec->input_sample_rate() != 16000) {
        esp_ae_rate_cvt_cfg_t input_resampler_cfg = RATE_CVT_CFG(
            codec->input_sample_rate(), ESP_AUDIO_SAMPLE_RATE_16K, codec->input_channels());
        auto resampler_ret = esp_ae_rate_cvt_open(&input_resampler_cfg, &input_resampler_);
        if (input_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create input resampler, error code: %d", resampler_ret);
        }
    }

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
    audio_engine_ = std::make_unique<AfeAudioEngine>();
#else
    audio_engine_ = std::make_unique<LiteAudioEngine>();
#endif

    audio_engine_->OnOutput([this](std::vector<int16_t>&& data) {
        PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue, std::move(data));
    });

    audio_engine_->OnVadStateChange([this](bool speaking) {
        voice_detected_ = speaking;
        if (callbacks_.on_vad_change) {
            callbacks_.on_vad_change(speaking);
        }
    });

    audio_engine_->OnWakeWordDetected([this](const std::string& wake_word) {
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
        if (callbacks_.on_wake_word_detected) {
            callbacks_.on_wake_word_detected(wake_word);
        }
    });

    esp_timer_create_args_t audio_power_timer_args = {
        .callback = [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->CheckAndUpdateAudioPowerState();
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "audio_power_timer",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&audio_power_timer_args, &audio_power_timer_);
}

void AudioService::Start() {
    service_stopped_.store(false);
    if (g_spare_tasks.capacity() < kMaxSpareTasks) {
        try {
            g_spare_tasks.reserve(kMaxSpareTasks);
        } catch (const std::bad_alloc&) {
        }
    }
    xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING |
                                           AS_EVENT_AUDIO_PROCESSOR_RUNNING | AS_EVENT_AUDIO_INPUT_STOP_REQUEST);

    esp_timer_start_periodic(audio_power_timer_, 1000000);

#if CONFIG_USE_AUDIO_PROCESSOR
    /* Start the audio input task */
    xTaskCreatePinnedToCore([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->AudioInputTask();
        vTaskDelete(NULL);
    }, "audio_input", 2048 * 3, this, 8, &audio_input_task_handle_, 0);

    /* Start the audio output task */
    xTaskCreate([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->AudioOutputTask();
        vTaskDelete(NULL);
    }, "audio_output", 2048 * 2, this, 4, &audio_output_task_handle_);
#else
    /* Start the audio input task */
    xTaskCreate([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->AudioInputTask();
        vTaskDelete(NULL);
    }, "audio_input", 2048 * 2, this, 8, &audio_input_task_handle_);

    /* Start the audio output task */
    xTaskCreate([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->AudioOutputTask();
        vTaskDelete(NULL);
    }, "audio_output", 3072, this, 4, &audio_output_task_handle_);
#endif

    /* Start the opus codec task */
    xTaskCreate([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->OpusCodecTask();
        vTaskDelete(NULL);
    }, "opus_codec", 2048 * 12, this, 2, &opus_codec_task_handle_);
}

void AudioService::Stop() {
    esp_timer_stop(audio_power_timer_);
    service_stopped_.store(true);
    xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING |
                                         AS_EVENT_WAKE_WORD_RUNNING |
                                         AS_EVENT_AUDIO_PROCESSOR_RUNNING);

    bool notify_drained = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        ++playback_generation_;
        audio_encode_queue_.clear();
        audio_decode_queue_.clear();
        audio_playback_queue_.clear();
        audio_testing_queue_.clear();
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
    }
    if (notify_drained && callbacks_.on_playback_drained) {
        callbacks_.on_playback_drained();
    }
}

bool AudioService::ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples) {
    if (!codec_->input_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableInput(true);
    }

    if (codec_->input_sample_rate() != sample_rate) {
        data.resize(samples * codec_->input_sample_rate() / sample_rate * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
        if (input_resampler_ != nullptr) {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            uint32_t in_sample_num = data.size() / codec_->input_channels();
            uint32_t output_samples = 0;
            esp_ae_rate_cvt_get_max_out_sample_num(input_resampler_, in_sample_num, &output_samples);
            auto resampled = std::vector<int16_t>(output_samples * codec_->input_channels());
            uint32_t actual_output = output_samples;
            esp_ae_rate_cvt_process(input_resampler_, (esp_ae_sample_t)data.data(), in_sample_num,
                                    (esp_ae_sample_t)resampled.data(), &actual_output);
            resampled.resize(actual_output * codec_->input_channels());
            data = std::move(resampled);
        }
    } else {
        data.resize(samples * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
    }

    /* Update the last input time */
    last_input_time_ = std::chrono::steady_clock::now();
    debug_statistics_.input_count++;

#if CONFIG_USE_AUDIO_DEBUGGER
    // 音频调试：发送原始音频数据
    if (audio_debugger_ == nullptr) {
        audio_debugger_ = std::make_unique<AudioDebugger>();
    }
    audio_debugger_->Feed(data);
#endif

    return true;
}

void AudioService::AudioInputTask() {
    constexpr EventBits_t kAudioInputActiveBits = AS_EVENT_AUDIO_TESTING_RUNNING |
                                                  AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING;

    while (true) {
        EventBits_t bits = xEventGroupWaitBits(event_group_, kAudioInputActiveBits |
                                                                 AS_EVENT_AUDIO_INPUT_STOP_REQUEST,
                                               pdFALSE, pdFALSE, portMAX_DELAY);

        if (service_stopped_.load()) {
            // ADC continuous mode keeps its hardware mutex from start until stop,
            // so the input task that started it must also stop it before exiting.
            if (codec_->input_enabled()) {
                codec_->EnableInput(false);
            }
            break;
        }

        if (bits & AS_EVENT_AUDIO_INPUT_STOP_REQUEST) {
            xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_INPUT_STOP_REQUEST);
            // Recheck the active state in this task. Audio capture may have been
            // enabled after the timer posted the stop request.
            bits = xEventGroupGetBits(event_group_);
            if ((bits & kAudioInputActiveBits) == 0) {
                if (codec_->input_enabled()) {
                    codec_->EnableInput(false);
                }
                // Do not process the stale active bits returned by waitBits().
                continue;
            }
        }

        if (audio_input_need_warmup_.exchange(false)) {
            vTaskDelay(pdMS_TO_TICKS(120));
            continue;
        }

        /* Used for audio testing in NetworkConfiguring mode by clicking the BOOT button */
        if (bits & AS_EVENT_AUDIO_TESTING_RUNNING) {
            if (audio_testing_queue_.size() >= AUDIO_TESTING_MAX_DURATION_MS / OPUS_FRAME_DURATION_MS) {
                ESP_LOGW(TAG, "Audio testing queue is full, stopping audio testing");
                EnableAudioTesting(false);
                continue;
            }
            std::vector<int16_t> data;
            int samples = OPUS_FRAME_DURATION_MS * 16000 / 1000;
            if (ReadAudioData(data, 16000, samples)) {
                // If input channels is 2, we need to fetch the left channel data
                if (codec_->input_channels() == 2) {
                    auto mono_data = std::vector<int16_t>(data.size() / 2);
                    for (size_t i = 0, j = 0; i < mono_data.size(); ++i, j += 2) {
                        mono_data[i] = data[j];
                    }
                    data = std::move(mono_data);
                }
                PushTaskToEncodeQueue(kAudioTaskTypeEncodeToTestingQueue, std::move(data));
                continue;
            }
        }

        /* Feed the selected audio engine */
        if (bits & (AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING)) {
            int samples = 160; // 10ms
            std::vector<int16_t> data;
            if (ReadAudioData(data, 16000, samples)) {
                {
                    // The engine can be released while music is streaming
                    std::lock_guard<std::mutex> engine_lock(g_engine_mutex);
                    if (audio_engine_ && audio_engine_initialized_) {
                        audio_engine_->Feed(std::move(data));
                    }
                }
                continue;
            }
        }

        // Read timeout/error should not terminate the input task.
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    ESP_LOGW(TAG, "Audio input task stopped");
}

void AudioService::AudioOutputTask() {
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this]() {
            return !audio_playback_queue_.empty() || service_stopped_.load();
        });
        if (service_stopped_.load()) {
            break;
        }
        {
            // Hanya penghitung (JANGAN ESP_LOG di sini: stack task ini kecil).
            const int64_t now_us = esp_timer_get_time();
            const int64_t last_us = g_diag_last_out_us.load();
            const int64_t gap_us = now_us - last_us;
            if (last_us != 0 && gap_us > kDiagGapUs && gap_us < kDiagStreamBreakUs) {
                ++g_diag_late_count;
                const uint32_t gap_ms = static_cast<uint32_t>(gap_us / 1000);
                if (gap_ms > g_diag_late_max_ms.load()) g_diag_late_max_ms.store(gap_ms);
            }
        }

        auto task = std::move(audio_playback_queue_.front());
        audio_playback_queue_.pop_front();
        output_in_flight_ = true;
        audio_queue_cv_.notify_all();
        lock.unlock();

        if (!codec_->output_enabled()) {
            esp_timer_stop(audio_power_timer_);
            esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
            codec_->EnableOutput(true);
        }
        // Penghalus suara musik: low-pass dua tahap (fixed-point, tanpa float) lalu gain turun.
        // Dipakai seperti jalur radio: meredam desis Opus bitrate rendah yang terdengar "cempreng"
        // di speaker kecil, tanpa memotong terlalu rendah. Hanya aktif saat mode musik.
        // kMusicLpAlpha (Q15, fs 24 kHz): 32768 = tanpa filter.
        //   26000 ~ 6 kHz per tahap (default) | 21000 ~ 3,8 kHz | 30000 ~ 9 kHz
        // kMusicGainQ8: 256 = 0 dB, 128 = -6 dB, 100 = -8 dB (sama dengan radio).
        if (g_music_mode) {
            constexpr int32_t kMusicLpAlpha = 26000;
            constexpr int32_t kMusicGainQ8 = 128;
            static int32_t lp1 = 0, lp2 = 0;
            for (auto& sample : task->pcm) {
                lp1 += (((int32_t)sample - lp1) * kMusicLpAlpha) >> 15;
                lp2 += ((lp1 - lp2) * kMusicLpAlpha) >> 15;
                sample = (int16_t)((lp2 * kMusicGainQ8) >> 8);
            }
        }
        codec_->OutputData(task->pcm);
        g_diag_last_out_us.store(esp_timer_get_time());

        /* Update the last output time */
        last_output_time_ = std::chrono::steady_clock::now();
        debug_statistics_.playback_count++;

        bool notify_drained = false;
        lock.lock();
#if CONFIG_USE_SERVER_AEC
        /* Record the timestamp for server AEC */
        if (task->timestamp > 0) {
            timestamp_queue_.push_back(task->timestamp);
        }
#endif
        output_in_flight_ = false;
        notify_drained = MarkPlaybackDrainedLocked();
        // Kembalikan task ke pool agar frame berikutnya tidak perlu alokasi.
        if (task && g_spare_tasks.size() < g_spare_tasks.capacity()) {
            g_spare_tasks.push_back(std::move(task));
        }
        audio_queue_cv_.notify_all();
        lock.unlock();

        if (notify_drained && callbacks_.on_playback_drained) {
            callbacks_.on_playback_drained();
        }
    }

    ESP_LOGW(TAG, "Audio output task stopped");
}

// Jitter buffer untuk suara xiaozhi: 5 paket x 60 ms = 300 ms, maksimal tunggu 350 ms.
static constexpr size_t kJitterPrebufferPackets = 5;
static constexpr int64_t kJitterPrebufferTimeoutUs = 350 * 1000;
static bool g_jitter_buffering = true;
static int64_t g_jitter_start_us = 0;

void AudioService::OpusCodecTask() {
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        // Jitter buffer: tunggu beberapa paket Opus terkumpul sebelum mulai decode,
        // supaya jaringan yang datang tidak merata tidak membuat suara patah-patah.
        auto decode_ready = [this]() -> bool {
            if (audio_decode_queue_.empty() ||
                audio_playback_queue_.size() >= MAX_PLAYBACK_TASKS_IN_QUEUE) {
                return false;
            }
            if (!g_jitter_buffering) {
                return true;
            }
            const int64_t now_us = esp_timer_get_time();
            if (g_jitter_start_us == 0) {
                g_jitter_start_us = now_us;
            }
            if (audio_decode_queue_.size() >= kJitterPrebufferPackets ||
                (now_us - g_jitter_start_us) >= kJitterPrebufferTimeoutUs) {
                g_jitter_buffering = false;
                return true;
            }
            return false;
        };
        audio_queue_cv_.wait_for(lock, std::chrono::milliseconds(40), [this, &decode_ready]() {
            return service_stopped_.load() ||
                   !audio_encode_queue_.empty() ||
                   decode_ready();
        });
        if (service_stopped_.load()) {
            break;
        }

        // Antrian kosong (selesai bicara atau kehabisan data): siapkan buffer lagi.
        if (audio_decode_queue_.empty() && audio_playback_queue_.empty() &&
            !decode_in_flight_ && !output_in_flight_) {
            g_jitter_buffering = true;
            g_jitter_start_us = 0;
        }

        /* Decode the audio from decode queue */
        if (decode_ready()) {
            auto packet = std::move(audio_decode_queue_.front());
            audio_decode_queue_.pop_front();
            decode_in_flight_ = true;
            const uint32_t generation = playback_generation_;
            audio_queue_cv_.notify_all();
            lock.unlock();

            std::unique_ptr<AudioTask> task;
            bool decoded = false;
            try {
            {
                std::lock_guard<std::mutex> pool_lock(audio_queue_mutex_);
                if (!g_spare_tasks.empty()) {
                    task = std::move(g_spare_tasks.back());
                    g_spare_tasks.pop_back();
                }
            }
            if (!task) {
                task = std::make_unique<AudioTask>();
            }
            task->type = kAudioTaskTypeDecodeToPlaybackQueue;
            task->timestamp = packet->timestamp;

            SetDecodeSampleRate(packet->sample_rate, packet->frame_duration);
            if (opus_decoder_ != nullptr) {
                if (g_decode_scratch.size() < static_cast<size_t>(decoder_frame_size_)) {
                    g_decode_scratch.resize(decoder_frame_size_);
                }

                esp_audio_dec_in_raw_t raw = {
                    .buffer = (uint8_t *)(packet->payload.data()),
                    .len = (uint32_t)(packet->payload.size()),
                    .consumed = 0,
                    .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
                };

                esp_audio_dec_out_frame_t out_frame = {
                    .buffer = (uint8_t *)(g_decode_scratch.data()),
                    .len = (uint32_t)(decoder_frame_size_ * sizeof(int16_t)),
                    .decoded_size = 0,
                };

                esp_audio_dec_info_t dec_info = {};
                std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
                auto ret = esp_opus_dec_decode(opus_decoder_, &raw, &out_frame, &dec_info);
                decoder_lock.unlock();

                if (ret == ESP_AUDIO_ERR_OK) {
                    const size_t decoded_samples = out_frame.decoded_size / sizeof(int16_t);
                    if (decoder_sample_rate_ != codec_->output_sample_rate() && output_resampler_ != nullptr) {
                        uint32_t target_size = 0;
                        esp_ae_rate_cvt_get_max_out_sample_num(output_resampler_, decoded_samples, &target_size);
                        task->pcm.resize(target_size);  // task bekas: kapasitas dipakai ulang
                        uint32_t actual_output = target_size;
                        esp_ae_rate_cvt_process(output_resampler_, (esp_ae_sample_t)g_decode_scratch.data(), decoded_samples,
                                                (esp_ae_sample_t)task->pcm.data(), &actual_output);
                        task->pcm.resize(actual_output);
                    } else {
                        task->pcm.assign(g_decode_scratch.begin(),
                                         g_decode_scratch.begin() + decoded_samples);
                    }
                    decoded = true;
                } else {
                    ++g_diag_decode_fail;
                    ESP_LOGE(TAG, "Failed to decode audio after resize, error code: %d", ret);
                }
            } else {
                ESP_LOGE(TAG, "Audio decoder is not configured");
            }
            } catch (const std::bad_alloc&) {
                // RAM internal terfragmentasi: buang frame ini, jangan reboot.
                decoded = false;
                ESP_LOGW(TAG, "Out of memory while decoding, frame dropped");
            }

            lock.lock();
            if (decoded && generation == playback_generation_ && !service_stopped_.load()) {
                try {
                    audio_playback_queue_.push_back(std::move(task));
                } catch (const std::bad_alloc&) {
                    ESP_LOGW(TAG, "Out of memory queuing playback frame, dropped");
                }
            }
            decode_in_flight_ = false;
            debug_statistics_.decode_count++;
            const bool notify_drained = MarkPlaybackDrainedLocked();
            const unsigned diag_dec_q = static_cast<unsigned>(audio_decode_queue_.size());
            const unsigned diag_play_q = static_cast<unsigned>(audio_playback_queue_.size());
            audio_queue_cv_.notify_all();
            lock.unlock();

            {
                // Ringkasan tiap 3 detik selama ada audio masuk. Cara baca:
                //  gaps>150ms  : paket TTS datang terlambat (jaringan/server/TLS)
                //  dropFull    : paket dibuang karena antrean decode penuh (datang bergerombol)
                //  late>150ms  : speaker kehabisan data -> celah suara yang terdengar
                //  decFail     : gagal decode Opus
                static int64_t last_diag_us = 0;
                static uint32_t last_diag_rx = 0;
                const int64_t now_us = esp_timer_get_time();
                const uint32_t rx = g_diag_rx_total.load();
                if (now_us - last_diag_us >= 3000000) {
                    if (rx != last_diag_rx) {
                        ESP_LOGI(TAG, "AudioDiag rx=%u gaps>150ms=%u(max %ums) dropFull=%u late>150ms=%u(max %ums) decFail=%u decQ=%u playQ=%u freeSram=%u largest=%u",
                                 (unsigned)rx, (unsigned)g_diag_rx_gap_count.load(), (unsigned)g_diag_rx_gap_max_ms.load(),
                                 (unsigned)g_diag_drop_full.load(), (unsigned)g_diag_late_count.load(),
                                 (unsigned)g_diag_late_max_ms.load(), (unsigned)g_diag_decode_fail.load(),
                                 diag_dec_q, diag_play_q,
                                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
                    }
                    last_diag_rx = rx;
                    last_diag_us = now_us;
                }
            }

            if (notify_drained && callbacks_.on_playback_drained) {
                callbacks_.on_playback_drained();
            }
            lock.lock();
        }

        /* Encode the audio to send queue */
        if (!audio_encode_queue_.empty()) {
            auto task = std::move(audio_encode_queue_.front());
            audio_encode_queue_.pop_front();
            audio_queue_cv_.notify_all();
            lock.unlock();

            try {
            auto packet = std::make_unique<AudioStreamPacket>();
            packet->frame_duration = OPUS_FRAME_DURATION_MS;
            packet->sample_rate = 16000;
            packet->timestamp = task->timestamp;
            if (opus_encoder_ != nullptr && task->pcm.size() == encoder_frame_size_) {
                std::vector<uint8_t> buf(encoder_outbuf_size_);

                esp_audio_enc_in_frame_t in = {
                    .buffer = (uint8_t *)(task->pcm.data()),
                    .len = (uint32_t)(encoder_frame_size_ * sizeof(int16_t)),
                };
                esp_audio_enc_out_frame_t out = {
                    .buffer = buf.data(),
                    .len = (uint32_t)encoder_outbuf_size_,
                    .encoded_bytes = 0,
                };

                auto ret = esp_opus_enc_process(opus_encoder_, &in, &out);
                if (ret == ESP_AUDIO_ERR_OK) {
                    packet->payload.assign(buf.data(), buf.data() + out.encoded_bytes);

                    if (task->type == kAudioTaskTypeEncodeToSendQueue) {
                        {
                            std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                            /* Never let a full send queue stall encoding: stale realtime
                             * audio is useless to the server, so drop the oldest packet. */
                            if (audio_send_queue_.size() >= MAX_SEND_PACKETS_IN_QUEUE) {
                                audio_send_queue_.pop_front();
                            }
                            audio_send_queue_.push_back(std::move(packet));
                        }
                        if (callbacks_.on_send_queue_available) {
                            callbacks_.on_send_queue_available();
                        }
                    } else if (task->type == kAudioTaskTypeEncodeToTestingQueue) {
                        std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                        audio_testing_queue_.push_back(std::move(packet));
                    }
                    debug_statistics_.encode_count++;
                } else {
                    ESP_LOGE(TAG, "Failed to encode audio, error code: %d", ret);
                }
            } else {
                ESP_LOGE(TAG, "Failed to encode audio: encoder not configured or invalid frame size (got %u, expected %u)",
                         task->pcm.size(), encoder_frame_size_);
            }
            } catch (const std::bad_alloc&) {
                // Buang frame mic ini; paket realtime yang telat tidak berguna.
                ESP_LOGW(TAG, "Out of memory while encoding, frame dropped");
            }
            lock.lock();
        }
    }

    ESP_LOGW(TAG, "Opus codec task stopped");
}

void AudioService::SetDecodeSampleRate(int sample_rate, int frame_duration) {
    if (decoder_sample_rate_ == sample_rate && decoder_duration_ms_ == frame_duration) {
        return;
    }

    std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
        opus_decoder_ = nullptr;
    }
    decoder_lock.unlock();

    esp_opus_dec_cfg_t opus_dec_cfg = OPUS_DEC_CFG(sample_rate, frame_duration);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio decoder, error code: %d", ret);
        return;
    }
    decoder_sample_rate_ = sample_rate;
    decoder_duration_ms_ = frame_duration;
    decoder_frame_size_ = decoder_sample_rate_ / 1000 * frame_duration;

    auto codec = Board::GetInstance().GetAudioCodec();
    if (decoder_sample_rate_ != codec->output_sample_rate()) {
        ESP_LOGI(TAG, "Resampling audio from %d to %d", decoder_sample_rate_, codec->output_sample_rate());
        if (output_resampler_ != nullptr) {
            esp_ae_rate_cvt_close(output_resampler_);
            output_resampler_ = nullptr;
        }
        esp_ae_rate_cvt_cfg_t output_resampler_cfg = RATE_CVT_CFG(
            decoder_sample_rate_, codec->output_sample_rate(), ESP_AUDIO_MONO);
        auto resampler_ret = esp_ae_rate_cvt_open(&output_resampler_cfg, &output_resampler_);
        if (output_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create output resampler, error code: %d", resampler_ret);
        }
    }
}

void AudioService::PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm) {
    auto task = std::make_unique<AudioTask>();
    task->type = type;
    task->pcm = std::move(pcm);

    uint32_t dropped_total = 0;
    {
        /* Push the task to the encode queue */
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);

        /* If the task is to send queue, we need to set the timestamp */
        if (type == kAudioTaskTypeEncodeToSendQueue && !timestamp_queue_.empty()) {
            if (timestamp_queue_.size() <= MAX_TIMESTAMPS_IN_QUEUE) {
                task->timestamp = timestamp_queue_.front();
            } else {
                ESP_LOGW(TAG, "Timestamp queue (%u) is full, dropping timestamp", timestamp_queue_.size());
            }
            timestamp_queue_.pop_front();
        }

        /* Microphone audio is realtime, so drop the oldest frame instead of blocking.
         * Blocking here would stall the audio engine task (AFE fetch) and deadlock the
         * whole input pipeline when the send queue stops being drained (e.g. network
         * congestion or a failed UDP send). */
        if (audio_encode_queue_.size() >= MAX_ENCODE_TASKS_IN_QUEUE) {
            audio_encode_queue_.pop_front();
            dropped_total = ++debug_statistics_.encode_drop_count;
        }

        audio_encode_queue_.push_back(std::move(task));
        audio_queue_cv_.notify_all();
    }

    /* Log outside the lock (UART writes are slow and would starve the codec task),
     * at most once per second. */
    if (dropped_total > 0) {
        int64_t now = esp_timer_get_time();
        if (now - last_encode_drop_log_time_ >= 1000000) {
            last_encode_drop_log_time_ = now;
            ESP_LOGW(TAG, "Encode queue is full, dropping oldest frame (dropped %lu so far)",
                     (unsigned long)dropped_total);
        }
    }
}

bool AudioService::PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait) {
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    {
        const int64_t now_us = esp_timer_get_time();
        const int64_t last_us = g_diag_last_rx_us.exchange(now_us);
        const int64_t gap_us = now_us - last_us;
        if (last_us != 0 && gap_us > kDiagGapUs && gap_us < kDiagStreamBreakUs) {
            ++g_diag_rx_gap_count;
            const uint32_t gap_ms = static_cast<uint32_t>(gap_us / 1000);
            if (gap_ms > g_diag_rx_gap_max_ms.load()) g_diag_rx_gap_max_ms.store(gap_ms);
        }
        ++g_diag_rx_total;
    }
    if (audio_decode_queue_.size() >= MAX_DECODE_PACKETS_IN_QUEUE) {
        if (wait) {
            audio_queue_cv_.wait(lock, [this]() {
                return service_stopped_.load() ||
                       audio_decode_queue_.size() < MAX_DECODE_PACKETS_IN_QUEUE;
            });
        } else {
            ++g_diag_drop_full;
            return false;
        }
    }
    if (service_stopped_.load()) {
        return false;
    }
    playback_drained_notified_ = false;
    audio_decode_queue_.push_back(std::move(packet));
    audio_queue_cv_.notify_all();
    return true;
}

std::unique_ptr<AudioStreamPacket> AudioService::PopPacketFromSendQueue() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (audio_send_queue_.empty()) {
        return nullptr;
    }
    auto packet = std::move(audio_send_queue_.front());
    audio_send_queue_.pop_front();
    audio_queue_cv_.notify_all();
    return packet;
}

void AudioService::EncodeWakeWord() {
    if (audio_engine_) {
        audio_engine_->EncodeWakeWordData();
    }
}

const std::string& AudioService::GetLastWakeWord() const {
    static const std::string empty;
    return audio_engine_ ? audio_engine_->GetLastDetectedWakeWord() : empty;
}

std::unique_ptr<AudioStreamPacket> AudioService::PopWakeWordPacket() {
    auto packet = std::make_unique<AudioStreamPacket>();
    if (audio_engine_ && audio_engine_->GetWakeWordOpus(packet->payload)) {
        return packet;
    }
    return nullptr;
}

void AudioService::EnableWakeWordDetection(bool enable) {
    ESP_LOGD(TAG, "%s wake word detection", enable ? "Enabling" : "Disabling");

    if (enable) {
        if (!InitializeAudioEngine() || !audio_engine_->HasWakeWord()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        audio_engine_->EnableWakeWordDetection(true);
        xEventGroupSetBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    } else {
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
        if (g_music_mode) {
            // Music is streaming: also stop the voice processor and give the engine
            // a moment to leave Feed() before it is released below.
            xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
            vTaskDelay(pdMS_TO_TICKS(60));
        }
        std::lock_guard<std::mutex> engine_lock(g_engine_mutex);
        if (audio_engine_initialized_ && audio_engine_ != nullptr) {
            audio_engine_->EnableWakeWordDetection(false);
            if (g_music_mode) {
                ESP_LOGI(TAG, "Music mode: releasing audio engine to free internal SRAM");
                audio_engine_->EnableVoiceProcessing(false);
                audio_engine_.reset();
                audio_engine_initialized_ = false;
            }
        }
    }
}

void AudioService::EnableVoiceProcessing(bool enable) {
    ESP_LOGD(TAG, "%s voice processing", enable ? "Enabling" : "Disabling");

    if (enable) {
        if (!InitializeAudioEngine()) {
            ESP_LOGE(TAG, "Voice processing NOT started: audio engine unavailable (music_mode=%d, free sram=%u)",
                     (int)g_music_mode, (unsigned)esp_get_free_internal_heap_size());
            return;
        }
        ESP_LOGI(TAG, "Voice processing started (free sram=%u)", (unsigned)esp_get_free_internal_heap_size());
        ResetDecoder();
        audio_input_need_warmup_ = true;
        {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        audio_engine_->EnableVoiceProcessing(true);
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
    } else {
        if (audio_engine_initialized_) {
            audio_engine_->EnableVoiceProcessing(false);
        }
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
    }
}

void AudioService::EnableAudioTesting(bool enable) {
    ESP_LOGI(TAG, "%s audio testing", enable ? "Enabling" : "Disabling");
    if (enable) {
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
    } else {
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
        /* Copy audio_testing_queue_ to audio_decode_queue_ */
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        audio_decode_queue_ = std::move(audio_testing_queue_);
        if (!audio_decode_queue_.empty()) {
            playback_drained_notified_ = false;
        }
        audio_queue_cv_.notify_all();
    }
}

void AudioService::EnableDeviceAec(bool enable) {
    ESP_LOGI(TAG, "%s device AEC", enable ? "Enabling" : "Disabling");
    device_aec_enabled_ = enable;
    if (audio_engine_initialized_) {
        audio_engine_->EnableDeviceAec(enable);
    } else {
        ESP_LOGI(TAG, "Deferring AEC change until the audio engine is initialized");
    }
}

void AudioService::SetCallbacks(AudioServiceCallbacks& callbacks) {
    callbacks_ = callbacks;
}

void AudioService::PlaySound(const std::string_view& ogg) {
    if (!codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableOutput(true);
    }

    const auto* buf = reinterpret_cast<const uint8_t*>(ogg.data());
    size_t size = ogg.size();
    auto demuxer = std::make_unique<OggDemuxer>();
    demuxer->OnDemuxerFinished([this](const uint8_t* data, int sample_rate, size_t size){
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = sample_rate;
        packet->frame_duration = 60;
        packet->payload.resize(size);
        std::memcpy(packet->payload.data(), data, size);
        PushPacketToDecodeQueue(std::move(packet), true);
    });
    demuxer->Reset();
    demuxer->Process(buf, size);
}

bool AudioService::IsIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return audio_encode_queue_.empty() && IsPlaybackDrainedLocked() && audio_testing_queue_.empty();
}

bool AudioService::IsPlaybackIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return IsPlaybackDrainedLocked();
}

void AudioService::ResetDecoder() {
    bool notify_drained = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        ++playback_generation_;
        std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
        if (opus_decoder_ != nullptr) {
            esp_opus_dec_reset(opus_decoder_);
        }
        decoder_lock.unlock();
        timestamp_queue_.clear();
        audio_decode_queue_.clear();
        audio_playback_queue_.clear();
        audio_testing_queue_.clear();
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
    }
    if (notify_drained && callbacks_.on_playback_drained) {
        callbacks_.on_playback_drained();
    }
}

bool AudioService::IsPlaybackDrainedLocked() const {
    return audio_decode_queue_.empty() && audio_playback_queue_.empty() &&
           !decode_in_flight_ && !output_in_flight_;
}

bool AudioService::MarkPlaybackDrainedLocked() {
    if (!IsPlaybackDrainedLocked() || playback_drained_notified_) {
        return false;
    }
    playback_drained_notified_ = true;
    return true;
}

void AudioService::CheckAndUpdateAudioPowerState() {
    auto now = std::chrono::steady_clock::now();
    auto input_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_input_time_).count();
    auto output_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_output_time_).count();
    if (input_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->input_enabled()) {
        // ADC continuous start/stop must run in the same task. Wake the audio
        // input task instead of closing the codec from the esp_timer task.
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_INPUT_STOP_REQUEST);
    }
    if (output_elapsed > AUDIO_POWER_TIMEOUT_MS) {
        // Idle lama: lepaskan pool buffer agar RAM kembali untuk wake word dll.
        std::lock_guard<std::mutex> pool_lock(audio_queue_mutex_);
        g_spare_tasks.clear();
    }
    if (output_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->output_enabled()) {
        // Keep TX clock when duplex RX is active; otherwise RX may stall on some boards.
        if (!(codec_->duplex() && codec_->input_enabled())) {
            codec_->EnableOutput(false);
        }
    }
    if (!codec_->input_enabled() && !codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
    }
}

void AudioService::SetModelsList(srmodel_list_t* models_list) {
    if (audio_engine_initialized_ && models_list_ != models_list) {
        ESP_LOGW(TAG, "Ignoring speech model replacement after audio engine initialization");
        return;
    }
    models_list_ = models_list;
}

bool AudioService::IsAfeWakeWord() {
    return audio_engine_initialized_ && audio_engine_->IsAfeWakeWord();
}

bool AudioService::InitializeAudioEngine() {
    // Serialize (re)initialization: it can be requested from the main task and the YouTube task.
    static std::mutex init_mutex;
    std::lock_guard<std::mutex> init_lock(init_mutex);

    if (!audio_engine_) {
        // The engine was released while music was streaming. Never rebuild it during
        // music (that would take the SRAM back); rebuild it once music mode is off.
        if (g_music_mode) {
            return false;
        }
        std::lock_guard<std::mutex> engine_lock(g_engine_mutex);
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
        audio_engine_ = std::make_unique<AfeAudioEngine>();
#else
        audio_engine_ = std::make_unique<LiteAudioEngine>();
#endif
        audio_engine_->OnOutput([this](std::vector<int16_t>&& data) {
            PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue, std::move(data));
        });
        audio_engine_->OnVadStateChange([this](bool speaking) {
            voice_detected_ = speaking;
            if (callbacks_.on_vad_change) {
                callbacks_.on_vad_change(speaking);
            }
        });
        audio_engine_->OnWakeWordDetected([this](const std::string& wake_word) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            if (callbacks_.on_wake_word_detected) {
                callbacks_.on_wake_word_detected(wake_word);
            }
        });
        ESP_LOGI(TAG, "Audio engine rebuilt after music mode");
    }

    if (audio_engine_initialized_) {
        return true;
    }

    if (!audio_engine_->Initialize(codec_, OPUS_FRAME_DURATION_MS, models_list_)) {
        ESP_LOGE(TAG, "Failed to initialize audio engine");
        return false;
    }

    audio_engine_initialized_ = true;
    audio_engine_->EnableDeviceAec(device_aec_enabled_);
    return true;
}
