#include "turret_control.hpp"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <algorithm>
#include <cmath>

namespace {

constexpr const char *TAG = "turret";

// --- GPIO Pins ---
constexpr gpio_num_t SERVO_PAN_PIN = GPIO_NUM_10;
constexpr gpio_num_t SERVO_TILT_PIN = GPIO_NUM_11;
constexpr gpio_num_t LASER_PIN = GPIO_NUM_14;

// --- LEDC PWM Configuration (50 Hz, 14-bit resolution) ---
constexpr ledc_timer_t SERVO_TIMER = LEDC_TIMER_0;
constexpr ledc_mode_t SERVO_SPEED_MODE = LEDC_LOW_SPEED_MODE;
constexpr ledc_channel_t PAN_CHANNEL = LEDC_CHANNEL_0;
constexpr ledc_channel_t TILT_CHANNEL = LEDC_CHANNEL_1;
constexpr uint32_t SERVO_FREQ_HZ = 50;
constexpr ledc_timer_bit_t SERVO_DUTY_RES = LEDC_TIMER_14_BIT;
constexpr uint32_t SERVO_MAX_DUTY = (1U << 14) - 1U;
constexpr uint32_t SERVO_PERIOD_US = 20000U;
constexpr uint32_t SERVO_MIN_PULSE_US = 500U;
constexpr uint32_t SERVO_MAX_PULSE_US = 2400U;
constexpr int AXIS_BOOT_DELAY_MS = 500;

// --- Calibration & Angle Bounds ---
constexpr float IMG_SIZE = 224.0f;
constexpr float IMG_CENTER = IMG_SIZE * 0.5f;
constexpr float CAM_HFOV_DEG = 60.0f;
constexpr float CAM_VFOV_DEG = 45.0f;

// Offset from Webcam lens center (0,0,0) to Servo pivot (cm):
// +X = right, +Y = up, +Z = forward
constexpr float OFFSET_X_CM = 0.0f;
constexpr float OFFSET_Y_CM = 0.0f;
constexpr float OFFSET_Z_CM = 0.0f;

// Direction multipliers (+1.0f or -1.0f if an axis moves opposite)
constexpr float PAN_DIR = 1.0f;
constexpr float TILT_DIR = 1.0f;

constexpr float PAN_CENTER_DEG = 90.0f;
constexpr float TILT_CENTER_DEG = 0.0f;
constexpr float MIN_PAN_DEG = 15.0f;
constexpr float MAX_PAN_DEG = 165.0f;
constexpr float MIN_TILT_DEG = 0.0f;
constexpr float MAX_TILT_DEG = 90.0f;

// --- Detection, Sweep & Safety Conditions ---
constexpr float MIN_DETECT_SCORE = 0.25f; // Production: 0.70f
constexpr float FALLBACK_DISTANCE_CM = 150.0f;
constexpr float EMA_ALPHA = 0.35f;
constexpr int64_t SWEEP_DURATION_US = 5000LL * 1000LL; // 5.0 seconds
constexpr int64_t RECHECK_HOLD_US = 800LL * 1000LL;    // 0.8 seconds
constexpr float SWEEP_AMPLITUDE_DEG = 8.0f;
constexpr float SWEEP_FREQ_HZ = 0.5f;

constexpr float MAX_SAFE_CURRENT_MA = 1800.0f;
constexpr float MIN_SAFE_VOLTAGE_V = 4.2f;

constexpr float PI_F = 3.14159265f;

enum class TurretMode {
  STANDBY,
  AIM_AND_SWEEP,
  RECHECK,
  SAFETY_BLOCK,
};

TurretMode s_mode = TurretMode::STANDBY;
float s_pan_deg = PAN_CENTER_DEG;
float s_tilt_deg = TILT_CENTER_DEG;
bool s_laser_on = false;
bool s_servos_attached = false;
int64_t s_phase_start_us = 0;

float deg_to_rad(float deg) { return deg * (PI_F / 180.0f); }
float rad_to_deg(float rad) { return rad * (180.0f / PI_F); }

const char *mode_to_str(TurretMode mode) {
  switch (mode) {
  case TurretMode::STANDBY:
    return "STANDBY";
  case TurretMode::AIM_AND_SWEEP:
    return "SWEEPING";
  case TurretMode::RECHECK:
    return "RECHECK";
  case TurretMode::SAFETY_BLOCK:
    return "SAFETY_BLOCK";
  }
  return "STANDBY";
}

void set_servo_angle(ledc_channel_t channel, float angle_deg) {
  float clamped = std::clamp(angle_deg, 0.0f, 180.0f);
  float pulse_us =
      SERVO_MIN_PULSE_US +
      (clamped / 180.0f) *
          static_cast<float>(SERVO_MAX_PULSE_US - SERVO_MIN_PULSE_US);
  uint32_t duty =
      static_cast<uint32_t>((pulse_us * static_cast<float>(SERVO_MAX_DUTY)) /
                            static_cast<float>(SERVO_PERIOD_US));
  ledc_set_duty(SERVO_SPEED_MODE, channel, duty);
  ledc_update_duty(SERVO_SPEED_MODE, channel);
  s_servos_attached = true;
}

void detach_servos(void) {
  if (!s_servos_attached) {
    return;
  }
  ledc_set_duty(SERVO_SPEED_MODE, PAN_CHANNEL, 0);
  ledc_update_duty(SERVO_SPEED_MODE, PAN_CHANNEL);
  ledc_set_duty(SERVO_SPEED_MODE, TILT_CHANNEL, 0);
  ledc_update_duty(SERVO_SPEED_MODE, TILT_CHANNEL);
  s_servos_attached = false;
}

void set_laser(bool on) {
  if (s_laser_on != on) {
    s_laser_on = on;
    gpio_set_level(LASER_PIN, on ? 1 : 0);
  }
}

void compute_parallax_angles(const dl::detect::result_t &box, float used_dist,
                             float *out_pan, float *out_tilt) {
  float cx = 0.5f * static_cast<float>(box.box[0] + box.box[2]);
  float cy = 0.5f * static_cast<float>(box.box[1] + box.box[3]);

  float nx = (cx - IMG_CENTER) / IMG_CENTER;
  float ny = (cy - IMG_CENTER) / IMG_CENTER;

  float theta_x = nx * deg_to_rad(CAM_HFOV_DEG * 0.5f);
  float theta_y = ny * deg_to_rad(CAM_VFOV_DEG * 0.5f);

  // 3D position relative to webcam
  float zc = used_dist;
  float xc = zc * std::tan(theta_x);
  float yc = -zc * std::tan(theta_y);

  // Shift origin from webcam to servo pivot
  float xs = xc - OFFSET_X_CM;
  float ys = yc - OFFSET_Y_CM;
  float zs = std::max(10.0f, zc - OFFSET_Z_CM);

  float pan = PAN_CENTER_DEG + PAN_DIR * rad_to_deg(std::atan2(xs, zs));
  float tilt =
      TILT_CENTER_DEG +
      TILT_DIR * rad_to_deg(std::atan2(ys, std::sqrt(xs * xs + zs * zs)));

  *out_pan = std::clamp(pan, MIN_PAN_DEG, MAX_PAN_DEG);
  *out_tilt = std::clamp(tilt, MIN_TILT_DEG, MAX_TILT_DEG);
}

} // namespace

void turret_init(void) {
  // 1. Laser GPIO (start OFF)
  gpio_config_t io_conf = {};
  io_conf.pin_bit_mask = (1ULL << LASER_PIN);
  io_conf.mode = GPIO_MODE_OUTPUT;
  io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
  io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
  io_conf.intr_type = GPIO_INTR_DISABLE;
  gpio_config(&io_conf);
  gpio_set_level(LASER_PIN, 0);
  s_laser_on = false;

  // 2. LEDC Timer for 50Hz PWM
  ledc_timer_config_t timer_conf = {};
  timer_conf.speed_mode = SERVO_SPEED_MODE;
  timer_conf.duty_resolution = SERVO_DUTY_RES;
  timer_conf.timer_num = SERVO_TIMER;
  timer_conf.freq_hz = SERVO_FREQ_HZ;
  timer_conf.clk_cfg = LEDC_AUTO_CLK;
  ESP_ERROR_CHECK(ledc_timer_config(&timer_conf));

  // 3. LEDC Channels for Pan & Tilt
  ledc_channel_config_t pan_conf = {};
  pan_conf.gpio_num = SERVO_PAN_PIN;
  pan_conf.speed_mode = SERVO_SPEED_MODE;
  pan_conf.channel = PAN_CHANNEL;
  pan_conf.intr_type = LEDC_INTR_DISABLE;
  pan_conf.timer_sel = SERVO_TIMER;
  pan_conf.duty = 0;
  pan_conf.hpoint = 0;
  ESP_ERROR_CHECK(ledc_channel_config(&pan_conf));

  ledc_channel_config_t tilt_conf = pan_conf;
  tilt_conf.gpio_num = SERVO_TILT_PIN;
  tilt_conf.channel = TILT_CHANNEL;
  ESP_ERROR_CHECK(ledc_channel_config(&tilt_conf));

  // 4. Move to Home (Pan=90, Tilt=0) sequentially, then detach PWM in STANDBY
  s_pan_deg = PAN_CENTER_DEG;
  s_tilt_deg = TILT_CENTER_DEG;
  set_servo_angle(PAN_CHANNEL, s_pan_deg);
  vTaskDelay(pdMS_TO_TICKS(AXIS_BOOT_DELAY_MS));
  set_servo_angle(TILT_CHANNEL, s_tilt_deg);
  vTaskDelay(pdMS_TO_TICKS(AXIS_BOOT_DELAY_MS));
  detach_servos();

  s_mode = TurretMode::STANDBY;
  s_phase_start_us = esp_timer_get_time();
  ESP_LOGI(TAG, "Turret initialized (Pan=GPIO%d, Tilt=GPIO%d, Laser=GPIO%d)",
           SERVO_PAN_PIN, SERVO_TILT_PIN, LASER_PIN);
}

TurretState turret_update(const std::list<dl::detect::result_t> &results,
                          float distance_cm, bool should_work,
                          float servo_curr_ma, float servo_volt_v) {
  int64_t now_us = esp_timer_get_time();

  // Power safety from INA219 (if INA219 is powered > 0.5V)
  bool ina_connected = (servo_volt_v > 0.5f);
  bool power_ok = !ina_connected || (servo_curr_ma <= MAX_SAFE_CURRENT_MA &&
                                     servo_volt_v >= MIN_SAFE_VOLTAGE_V);

  // Pick highest-scoring pigeon above threshold
  const dl::detect::result_t *best = nullptr;
  float best_score = MIN_DETECT_SCORE;
  for (const auto &res : results) {
    if (res.score >= best_score) {
      best_score = res.score;
      best = &res;
    }
  }

  float used_dist = (distance_cm > 5.0f) ? distance_cm : FALLBACK_DISTANCE_CM;
  bool safety_ok = should_work && power_ok;

  switch (s_mode) {
  case TurretMode::STANDBY:
    set_laser(false);
    detach_servos();
    if (best != nullptr) {
      if (safety_ok) {
        float target_pan = PAN_CENTER_DEG;
        float target_tilt = TILT_CENTER_DEG;
        compute_parallax_angles(*best, used_dist, &target_pan, &target_tilt);
        s_pan_deg = target_pan;
        s_tilt_deg = target_tilt;
        s_mode = TurretMode::AIM_AND_SWEEP;
        s_phase_start_us = now_us;
        set_servo_angle(PAN_CHANNEL, s_pan_deg);
        set_servo_angle(TILT_CHANNEL, s_tilt_deg);
        set_laser(true);
      } else {
        s_mode = TurretMode::SAFETY_BLOCK;
        set_laser(false);
        detach_servos();
      }
    }
    break;

  case TurretMode::AIM_AND_SWEEP: {
    if (!safety_ok) {
      s_mode = TurretMode::SAFETY_BLOCK;
      set_laser(false);
      detach_servos();
      break;
    }

    if (best != nullptr) {
      float target_pan = s_pan_deg;
      float target_tilt = s_tilt_deg;
      compute_parallax_angles(*best, used_dist, &target_pan, &target_tilt);
      s_pan_deg = EMA_ALPHA * target_pan + (1.0f - EMA_ALPHA) * s_pan_deg;
      s_tilt_deg = EMA_ALPHA * target_tilt + (1.0f - EMA_ALPHA) * s_tilt_deg;
    }

    int64_t elapsed_us = now_us - s_phase_start_us;
    if (elapsed_us >= SWEEP_DURATION_US) {
      // Sweep done -> Laser OFF & recheck if bird is still present
      set_laser(false);
      s_mode = TurretMode::RECHECK;
      s_phase_start_us = now_us;
    } else {
      float elapsed_s = static_cast<float>(elapsed_us) * 1e-6f;
      float sweep_pan =
          std::clamp(s_pan_deg + SWEEP_AMPLITUDE_DEG *
                                     std::sin(2.0f * PI_F * SWEEP_FREQ_HZ *
                                              elapsed_s),
                     MIN_PAN_DEG, MAX_PAN_DEG);
      set_servo_angle(PAN_CHANNEL, sweep_pan);
      set_servo_angle(TILT_CHANNEL, s_tilt_deg);
      set_laser(true);
    }
    break;
  }

  case TurretMode::RECHECK:
    set_laser(false);
    if ((now_us - s_phase_start_us) >= RECHECK_HOLD_US) {
      if (best != nullptr) {
        if (safety_ok) {
          float target_pan = s_pan_deg;
          float target_tilt = s_tilt_deg;
          compute_parallax_angles(*best, used_dist, &target_pan, &target_tilt);
          s_pan_deg = target_pan;
          s_tilt_deg = target_tilt;
          s_mode = TurretMode::AIM_AND_SWEEP;
          s_phase_start_us = now_us;
          set_servo_angle(PAN_CHANNEL, s_pan_deg);
          set_servo_angle(TILT_CHANNEL, s_tilt_deg);
          set_laser(true);
        } else {
          s_mode = TurretMode::SAFETY_BLOCK;
          detach_servos();
        }
      } else {
        // Bird gone -> return Home & detach in STANDBY
        s_pan_deg = PAN_CENTER_DEG;
        s_tilt_deg = TILT_CENTER_DEG;
        set_servo_angle(PAN_CHANNEL, s_pan_deg);
        set_servo_angle(TILT_CHANNEL, s_tilt_deg);
        s_mode = TurretMode::STANDBY;
      }
    }
    break;

  case TurretMode::SAFETY_BLOCK:
    set_laser(false);
    detach_servos();
    if (best == nullptr || safety_ok) {
      s_mode = TurretMode::STANDBY;
    }
    break;
  }

  const char *safety_str =
      (s_mode == TurretMode::SAFETY_BLOCK || !power_ok) ? "BLOCKED" : "SAFE";
  return {s_pan_deg, s_tilt_deg, s_laser_on,
          used_dist, mode_to_str(s_mode), safety_str};
}
