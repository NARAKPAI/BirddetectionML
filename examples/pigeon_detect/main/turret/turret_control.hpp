#pragma once

#include "dl_detect_define.hpp"
#include <list>

struct TurretState {
  float pan_deg;
  float tilt_deg;
  bool laser_on;
  float used_distance_cm;
  const char *state_name;
  const char *safety_status;
};

/**
 * @brief Initialize Pan/Tilt LEDC PWM (50Hz, 14-bit) and Laser GPIO (GPIO 14),
 *        move to home (90, 0) sequentially, then detach PWM in STANDBY.
 */
void turret_init(void);

/**
 * @brief Run closed-loop turret state machine:
 *        STANDBY -> AIM_AND_SWEEP (~5s) -> RECHECK -> STANDBY / SAFETY_BLOCK.
 */
TurretState turret_update(const std::list<dl::detect::result_t> &results,
                          float distance_cm, bool should_work,
                          float servo_curr_ma, float servo_volt_v);
