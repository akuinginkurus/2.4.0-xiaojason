#ifndef _POCKET_MOTOR_CONTROLLER_H_
#define _POCKET_MOTOR_CONTROLLER_H_

#include <cstdint>

// Motor sudah dihapus dari robot ini (GPIO-nya dipakai untuk ESP32-CAM).
// Kelas kosong ini hanya supaya dance_player.cc tetap bisa dikompilasi tanpa diubah.
// DancePlayer selalu dipanggil dengan motor = nullptr, jadi fungsi ini tidak pernah jalan.
class MotorController {
public:
    bool Drive(int, int, uint32_t) { return false; }
    void Stop() {}
};

#endif  // _POCKET_MOTOR_CONTROLLER_H_
