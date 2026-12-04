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
