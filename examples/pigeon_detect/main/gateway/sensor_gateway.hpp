#pragma once

/**
 * @brief Start the VL53L0X + Wi-Fi + Firebase sensor gateway task pinned to Core 0.
 *
 * Kept separate from the ML inference task (Core 1) so both run concurrently
 * on a single ESP32-S3 without mixing camera/ML logic and sensor logic.
 */
void start_sensor_gateway(void);
