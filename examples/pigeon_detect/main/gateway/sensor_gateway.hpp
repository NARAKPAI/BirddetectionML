#pragma once

/**
 * @brief Start the VL53L0X + Wi-Fi + ESP-NOW + Firebase sensor gateway task pinned to Core 0.
 *
 * Kept separate from the ML inference task (Core 1) so both run concurrently
 * on a single ESP32-S3 without mixing camera/ML logic and sensor logic.
 */
void start_sensor_gateway(void);

/**
 * @brief Update the latest AI pigeon detection result from Core 1.
 *
 * @param bird_detected True if at least one pigeon was detected in the latest frame.
 * @param confidence    Highest detection confidence percentage (0.0 - 100.0).
 */
void update_ai_detection(bool bird_detected, float confidence);

/**
 * @brief Get the latest VL53L0X distance in cm (-1.0f if out of range or unavailable).
 */
float get_latest_distance_cm(void);

/**
 * @brief Get the latest fail-fast pipeline decision from Core 0.
 */
bool get_gateway_should_work(void);

/**
 * @brief Get the latest INA219 servo power readings from Core 0.
 */
void get_servo_power_status(float *out_voltage_v, float *out_current_ma,
                            float *out_power_mw);

/**
 * @brief Update latest turret & safety status from Core 1 for Firebase RTDB.
 */
void update_turret_telemetry(const char *turret_state,
                             const char *safety_status, float pan_deg,
                             float tilt_deg, bool laser_on);
