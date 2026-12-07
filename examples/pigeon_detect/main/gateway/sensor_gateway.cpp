#include "sensor_gateway.hpp"

#include "driver/i2c.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_now.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include <cmath>
#include <cstdio>
#include <cstring>

#if __has_include("secrets.h")
#include "secrets.h"
#define HAS_SECRETS 1
#else
#include "secrets.h.example"
#define HAS_SECRETS 0
#endif

namespace {

constexpr const char *TAG = "sensor_gw";

// I2C & VL53L0X configuration (I2C_NUM_0: SDA=4, SCL=5)
constexpr i2c_port_t I2C_PORT = I2C_NUM_0;
constexpr int SDA_PIN = 4;
constexpr int SCL_PIN = 5;
constexpr uint32_t I2C_FREQ_HZ = 100000;
constexpr uint8_t VL53L0X_ADDR = 0x29;

// I2C & INA219 configuration (I2C_NUM_1: SDA=8, SCL=9)
constexpr i2c_port_t INA_I2C_PORT = I2C_NUM_1;
constexpr int INA_SDA_PIN = 8;
constexpr int INA_SCL_PIN = 9;
constexpr uint8_t INA219_ADDR = 0x40;
constexpr uint8_t INA219_REG_CONFIG = 0x00;
constexpr uint8_t INA219_REG_BUS_V = 0x02;
constexpr uint8_t INA219_REG_POWER = 0x03;
constexpr uint8_t INA219_REG_CURRENT = 0x04;
constexpr uint8_t INA219_REG_CALIBRATION = 0x05;

// VL53L0X registers
constexpr uint8_t REG_SYSRANGE_START = 0x00;
constexpr uint8_t REG_SYSTEM_INTERRUPT_CLEAR = 0x0B;
constexpr uint8_t REG_RESULT_INTERRUPT_STATUS = 0x13;
constexpr uint8_t REG_RESULT_RANGE_STATUS = 0x14;
constexpr uint8_t REG_IDENTIFICATION_MODEL_ID = 0xC0;

constexpr uint32_t PUBLISH_INTERVAL_MS = 2000;
constexpr int64_t NODE_OFFLINE_TIMEOUT_US = 10LL * 1000LL * 1000LL;
constexpr float MIN_LDR_PERCENT = 70.0f;      // Production: 30.0f
constexpr float MIN_AI_CONFIDENCE = 60.0f;   // Production: 70.0f
constexpr float SAFE_DISTANCE_CM = 10.0f;  // Production: >= 30.0f
constexpr float VL53L0X_OFFSET_CM = -6.0f; // Calibration offset (subtract 6 cm)
constexpr float MAX_TEMP_C = 45.0f;

// Packed struct matching Node 1 (ESP32 Arduino) ESP-NOW payload
struct __attribute__((packed)) Node1Packet {
  int32_t pir;
  float ldr_percent;
  float temp;
  float hum;
};

struct AiState {
  bool bird_detected;
  float confidence;
};

struct PipelineResult {
  bool should_work;
  const char *reason;
};

constexpr EventBits_t WIFI_CONNECTED_BIT = BIT0;
EventGroupHandle_t s_wifi_events = nullptr;
uint8_t s_stop_variable = 0;

portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
Node1Packet s_node1_data = {};
bool s_node1_has_data = false;
int64_t s_node1_last_rx_us = 0;
AiState s_ai_state = {false, 0.0f};
float s_latest_distance_cm = -1.0f;
bool s_should_work = false;
float s_servo_voltage_v = 0.0f;
float s_servo_current_ma = 0.0f;
float s_servo_power_mw = 0.0f;
const char *s_turret_state = "STANDBY";
const char *s_safety_status = "SAFE";
float s_pan_deg = 90.0f;
float s_tilt_deg = 0.0f;
bool s_laser_on = false;

esp_err_t i2c_write_reg(uint8_t reg, uint8_t val) {
  uint8_t buf[2] = {reg, val};
  return i2c_master_write_to_device(I2C_PORT, VL53L0X_ADDR, buf, sizeof(buf),
                                    pdMS_TO_TICKS(50));
}

esp_err_t i2c_read_reg(uint8_t reg, uint8_t *out_val) {
  return i2c_master_write_read_device(I2C_PORT, VL53L0X_ADDR, &reg, 1, out_val,
                                      1, pdMS_TO_TICKS(50));
}

esp_err_t i2c_read_bytes(uint8_t reg, uint8_t *buf, size_t len) {
  return i2c_master_write_read_device(I2C_PORT, VL53L0X_ADDR, &reg, 1, buf, len,
                                      pdMS_TO_TICKS(50));
}

esp_err_t i2c_write_bytes(uint8_t reg, const uint8_t *buf, size_t len) {
  uint8_t tmp[16];
  if (len + 1 > sizeof(tmp)) {
    return ESP_ERR_INVALID_SIZE;
  }
  tmp[0] = reg;
  std::memcpy(tmp + 1, buf, len);
  return i2c_master_write_to_device(I2C_PORT, VL53L0X_ADDR, tmp, len + 1,
                                    pdMS_TO_TICKS(50));
}

esp_err_t i2c_write_reg16(uint8_t reg, uint16_t val) {
  uint8_t buf[3] = {reg, static_cast<uint8_t>((val >> 8) & 0xFF),
                    static_cast<uint8_t>(val & 0xFF)};
  return i2c_master_write_to_device(I2C_PORT, VL53L0X_ADDR, buf, sizeof(buf),
                                    pdMS_TO_TICKS(50));
}

bool vl53l0x_get_spad_info(uint8_t *count, bool *type_is_aperture) {
  i2c_write_reg(0x80, 0x01);
  i2c_write_reg(0xFF, 0x01);
  i2c_write_reg(0x00, 0x00);
  i2c_write_reg(0xFF, 0x06);
  uint8_t reg83 = 0;
  i2c_read_reg(0x83, &reg83);
  i2c_write_reg(0x83, reg83 | 0x04);
  i2c_write_reg(0xFF, 0x07);
  i2c_write_reg(0x81, 0x01);
  i2c_write_reg(0x80, 0x01);
  i2c_write_reg(0x94, 0x6B);
  i2c_write_reg(0x83, 0x00);

  int64_t deadline = esp_timer_get_time() + 500000LL;
  uint8_t status = 0;
  while (true) {
    if (i2c_read_reg(0x83, &status) == ESP_OK && status != 0x00) {
      break;
    }
    if (esp_timer_get_time() > deadline) {
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }

  i2c_write_reg(0x83, 0x01);
  uint8_t tmp = 0;
  i2c_read_reg(0x92, &tmp);
  *count = tmp & 0x7F;
  *type_is_aperture = ((tmp >> 7) & 0x01) != 0;

  i2c_write_reg(0x81, 0x00);
  i2c_write_reg(0xFF, 0x06);
  i2c_read_reg(0x83, &reg83);
  i2c_write_reg(0x83, reg83 & ~0x04);
  i2c_write_reg(0xFF, 0x01);
  i2c_write_reg(0x00, 0x01);
  i2c_write_reg(0xFF, 0x00);
  i2c_write_reg(0x80, 0x00);
  return true;
}

bool vl53l0x_perform_single_ref_cal(uint8_t vhv_init_byte) {
  i2c_write_reg(REG_SYSRANGE_START, 0x01 | vhv_init_byte);
  int64_t deadline = esp_timer_get_time() + 500000LL;
  uint8_t intr = 0;
  while (true) {
    if (i2c_read_reg(REG_RESULT_INTERRUPT_STATUS, &intr) == ESP_OK &&
        (intr & 0x07) != 0) {
      break;
    }
    if (esp_timer_get_time() > deadline) {
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  i2c_write_reg(REG_SYSTEM_INTERRUPT_CLEAR, 0x01);
  i2c_write_reg(REG_SYSRANGE_START, 0x00);
  return true;
}

esp_err_t ina_write_reg16(uint8_t reg, uint16_t val) {
  uint8_t buf[3] = {reg, static_cast<uint8_t>((val >> 8) & 0xFF),
                    static_cast<uint8_t>(val & 0xFF)};
  return i2c_master_write_to_device(INA_I2C_PORT, INA219_ADDR, buf, sizeof(buf),
                                    pdMS_TO_TICKS(50));
}

esp_err_t ina_read_reg16(uint8_t reg, uint16_t *out_val) {
  uint8_t buf[2] = {};
  esp_err_t err = i2c_master_write_read_device(
      INA_I2C_PORT, INA219_ADDR, &reg, 1, buf, sizeof(buf), pdMS_TO_TICKS(50));
  if (err == ESP_OK) {
    *out_val = (static_cast<uint16_t>(buf[0]) << 8) | buf[1];
  }
  return err;
}

bool init_i2c_and_ina219() {
  i2c_config_t conf = {};
  conf.mode = I2C_MODE_MASTER;
  conf.sda_io_num = INA_SDA_PIN;
  conf.scl_io_num = INA_SCL_PIN;
  conf.sda_pullup_en = GPIO_PULLUP_ENABLE;
  conf.scl_pullup_en = GPIO_PULLUP_ENABLE;
  conf.master.clk_speed = I2C_FREQ_HZ;

  if (i2c_param_config(INA_I2C_PORT, &conf) != ESP_OK) {
    return false;
  }
  if (i2c_driver_install(INA_I2C_PORT, conf.mode, 0, 0, 0) != ESP_OK) {
    return false;
  }

  // Calibration for 32V, 2A range (0.1 Ohm shunt): Cal = 4096, 0.1 mA/bit, 2 mW/bit
  if (ina_write_reg16(INA219_REG_CALIBRATION, 4096) != ESP_OK) {
    ESP_LOGW(TAG, "INA219 not detected on SDA=%d SCL=%d", INA_SDA_PIN,
             INA_SCL_PIN);
    return false;
  }
  // 32V range, 320mV gain (/8), 12-bit ADC, continuous shunt & bus
  if (ina_write_reg16(INA219_REG_CONFIG, 0x399F) != ESP_OK) {
    return false;
  }

  ESP_LOGI(TAG, "INA219 initialized (SDA=%d, SCL=%d)", INA_SDA_PIN, INA_SCL_PIN);
  return true;
}

void read_ina219(float *out_v, float *out_ma, float *out_mw) {
  uint16_t raw_bus = 0;
  uint16_t raw_curr = 0;
  uint16_t raw_pwr = 0;

  if (ina_read_reg16(INA219_REG_BUS_V, &raw_bus) == ESP_OK) {
    *out_v = static_cast<float>((raw_bus >> 3) * 4) * 0.001f;
  }
  if (ina_read_reg16(INA219_REG_CURRENT, &raw_curr) == ESP_OK) {
    *out_ma = static_cast<float>(static_cast<int16_t>(raw_curr)) * 0.1f;
  }
  if (ina_read_reg16(INA219_REG_POWER, &raw_pwr) == ESP_OK) {
    *out_mw = static_cast<float>(raw_pwr) * 2.0f;
  }
}

bool vl53l0x_configure() {
  uint8_t model_id = 0;
  if (i2c_read_reg(REG_IDENTIFICATION_MODEL_ID, &model_id) != ESP_OK ||
      model_id != 0xEE) {
    ESP_LOGW(TAG, "VL53L0X not detected on SDA=%d SCL=%d (id=0x%02X)", SDA_PIN,
             SCL_PIN, model_id);
    return false;
  }

  // 1. DataInit: 2V8 mode + I2C standard mode + stop_variable
  uint8_t vhv_cfg = 0;
  if (i2c_read_reg(0x89, &vhv_cfg) == ESP_OK) {
    i2c_write_reg(0x89, vhv_cfg | 0x01);
  }
  i2c_write_reg(0x88, 0x00);
  i2c_write_reg(0x80, 0x01);
  i2c_write_reg(0xFF, 0x01);
  i2c_write_reg(0x00, 0x00);
  i2c_read_reg(0x91, &s_stop_variable);
  i2c_write_reg(0x00, 0x01);
  i2c_write_reg(0xFF, 0x00);
  i2c_write_reg(0x80, 0x00);

  // Disable SIGNAL_RATE_MSRC (bit 1) and SIGNAL_RATE_PRE_RANGE (bit 4) checks
  uint8_t msrc_cfg = 0;
  if (i2c_read_reg(0x60, &msrc_cfg) == ESP_OK) {
    i2c_write_reg(0x60, msrc_cfg | 0x12);
  }
  // Set final range signal rate limit to 0.25 MCPS (0.25 * 128 = 32)
  i2c_write_reg16(0x44, 32);
  i2c_write_reg(0x01, 0xFF);

  // 2. StaticInit: SPAD calibration
  uint8_t spad_count = 0;
  bool spad_type_is_aperture = false;
  if (!vl53l0x_get_spad_info(&spad_count, &spad_type_is_aperture)) {
    ESP_LOGW(TAG, "VL53L0X get_spad_info failed");
    return false;
  }

  uint8_t ref_spad_map[6] = {};
  i2c_read_bytes(0xB0, ref_spad_map, sizeof(ref_spad_map));
  i2c_write_reg(0xFF, 0x01);
  i2c_write_reg(0x4F, 0x00);
  i2c_write_reg(0x4E, 0x2C);
  i2c_write_reg(0xFF, 0x00);
  i2c_write_reg(0xB6, 0xB4);

  uint8_t first_spad = spad_type_is_aperture ? 12 : 0;
  uint8_t spads_enabled = 0;
  for (uint8_t i = 0; i < 48; ++i) {
    if (i < first_spad || spads_enabled == spad_count) {
      ref_spad_map[i / 8] &= ~(1U << (i % 8));
    } else if ((ref_spad_map[i / 8] >> (i % 8)) & 0x01U) {
      spads_enabled++;
    }
  }
  i2c_write_bytes(0xB0, ref_spad_map, sizeof(ref_spad_map));

  // 3. Default tuning settings (ST/Pololu VL53L0X sequence)
  static constexpr uint8_t kTuning[][2] = {
      {0xFF, 0x01}, {0x00, 0x00}, {0xFF, 0x00}, {0x09, 0x00}, {0x10, 0x00},
      {0x11, 0x00}, {0x24, 0x01}, {0x25, 0xFF}, {0x75, 0x00}, {0xFF, 0x01},
      {0x4E, 0x2C}, {0x48, 0x00}, {0x30, 0x20}, {0xFF, 0x00}, {0x30, 0x09},
      {0x54, 0x00}, {0x31, 0x04}, {0x32, 0x03}, {0x40, 0x83}, {0x46, 0x25},
      {0x60, 0x00}, {0x27, 0x00}, {0x50, 0x06}, {0x51, 0x00}, {0x52, 0x96},
      {0x56, 0x08}, {0x57, 0x30}, {0x61, 0x00}, {0x62, 0x00}, {0x64, 0x00},
      {0x65, 0x00}, {0x66, 0xA0}, {0xFF, 0x01}, {0x22, 0x32}, {0x47, 0x14},
      {0x49, 0xFF}, {0x4A, 0x00}, {0xFF, 0x00}, {0x7A, 0x0A}, {0x7B, 0x00},
      {0x78, 0x21}, {0xFF, 0x01}, {0x23, 0x34}, {0x42, 0x00}, {0x44, 0xFF},
      {0x45, 0x26}, {0x46, 0x05}, {0x40, 0x40}, {0x0E, 0x06}, {0x20, 0x1A},
      {0x43, 0x40}, {0xFF, 0x00}, {0x34, 0x03}, {0x35, 0x44}, {0xFF, 0x01},
      {0x31, 0x04}, {0x4B, 0x09}, {0x4C, 0x05}, {0x4D, 0x04}, {0xFF, 0x00},
      {0x44, 0x00}, {0x45, 0x20}, {0x47, 0x08}, {0x48, 0x28}, {0x67, 0x00},
      {0x70, 0x04}, {0x71, 0x01}, {0x72, 0xFE}, {0x76, 0x00}, {0x77, 0x00},
      {0xFF, 0x01}, {0x0D, 0x01}, {0xFF, 0x00}, {0x80, 0x01}, {0x01, 0xF8},
      {0xFF, 0x01}, {0x8E, 0x01}, {0x00, 0x01}, {0xFF, 0x00}, {0x80, 0x00},
  };
  for (const auto &kv : kTuning) {
    i2c_write_reg(kv[0], kv[1]);
  }

  // 4. Configure GPIO interrupt: new sample ready, active low
  i2c_write_reg(0x0A, 0x04);
  uint8_t hv_mux = 0;
  if (i2c_read_reg(0x84, &hv_mux) == ESP_OK) {
    i2c_write_reg(0x84, hv_mux & ~0x10);
  }
  i2c_write_reg(REG_SYSTEM_INTERRUPT_CLEAR, 0x01);

  // 5. Reference Calibration (VHV + Phase)
  i2c_write_reg(0x01, 0x01);
  if (!vl53l0x_perform_single_ref_cal(0x40)) {
    ESP_LOGW(TAG, "VL53L0X VHV calibration failed");
    return false;
  }
  i2c_write_reg(0x01, 0x02);
  if (!vl53l0x_perform_single_ref_cal(0x00)) {
    ESP_LOGW(TAG, "VL53L0X phase calibration failed");
    return false;
  }
  // Restore sequence config (DSS + PreRange + FinalRange)
  i2c_write_reg(0x01, 0xE8);

  ESP_LOGI(TAG, "VL53L0X initialized (SDA=%d, SCL=%d, SPAD=%u)", SDA_PIN,
           SCL_PIN, spad_count);
  return true;
}

bool init_i2c_and_vl53l0x() {
  i2c_config_t conf = {};
  conf.mode = I2C_MODE_MASTER;
  conf.sda_io_num = SDA_PIN;
  conf.scl_io_num = SCL_PIN;
  conf.sda_pullup_en = GPIO_PULLUP_ENABLE;
  conf.scl_pullup_en = GPIO_PULLUP_ENABLE;
  conf.master.clk_speed = I2C_FREQ_HZ;

  if (i2c_param_config(I2C_PORT, &conf) != ESP_OK) {
    return false;
  }
  if (i2c_driver_install(I2C_PORT, conf.mode, 0, 0, 0) != ESP_OK) {
    return false;
  }
  return vl53l0x_configure();
}

// Single-shot ranging (same flow as Adafruit/Pololu) so HTTP delays or
// transient EMI/glitches cannot permanently stall continuous mode.
float read_vl53l0x_cm(float previous_cm, bool *out_ok) {
  if (out_ok) {
    *out_ok = false;
  }

  if (i2c_write_reg(0x80, 0x01) != ESP_OK ||
      i2c_write_reg(0xFF, 0x01) != ESP_OK ||
      i2c_write_reg(0x00, 0x00) != ESP_OK ||
      i2c_write_reg(0x91, s_stop_variable) != ESP_OK ||
      i2c_write_reg(0x00, 0x01) != ESP_OK ||
      i2c_write_reg(0xFF, 0x00) != ESP_OK ||
      i2c_write_reg(0x80, 0x00) != ESP_OK ||
      i2c_write_reg(REG_SYSRANGE_START, 0x01) != ESP_OK) {
    return previous_cm;
  }

  // Wait for start bit to clear (up to 60 ms)
  int64_t deadline = esp_timer_get_time() + 60000LL;
  uint8_t start_reg = 0x01;
  while (true) {
    if (i2c_read_reg(REG_SYSRANGE_START, &start_reg) != ESP_OK) {
      return previous_cm;
    }
    if ((start_reg & 0x01) == 0) {
      break;
    }
    if (esp_timer_get_time() > deadline) {
      return previous_cm;
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }

  // Wait for measurement ready interrupt (up to 120 ms)
  deadline = esp_timer_get_time() + 120000LL;
  uint8_t intr = 0;
  while (true) {
    if (i2c_read_reg(REG_RESULT_INTERRUPT_STATUS, &intr) != ESP_OK) {
      return previous_cm;
    }
    if ((intr & 0x07) != 0) {
      break;
    }
    if (esp_timer_get_time() > deadline) {
      return previous_cm;
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }

  uint8_t data[12] = {};
  if (i2c_read_bytes(REG_RESULT_RANGE_STATUS, data, sizeof(data)) != ESP_OK) {
    return previous_cm;
  }
  i2c_write_reg(REG_SYSTEM_INTERRUPT_CLEAR, 0x01);

  if (out_ok) {
    *out_ok = true;
  }

  uint8_t range_status = (data[0] & 0x78) >> 3;
  uint16_t range_mm = static_cast<uint16_t>((data[10] << 8) | data[11]);

  if (range_status == 4 || range_mm == 0 || range_mm > 2000) {
    return -1.0f;
  }
  float cm = (static_cast<float>(range_mm) / 10.0f) + VL53L0X_OFFSET_CM;
  return (cm > 0.0f) ? cm : 0.0f;
}

void wifi_event_handler(void *arg, esp_event_base_t event_base,
                        int32_t event_id, void *event_data) {
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (event_base == WIFI_EVENT &&
             event_id == WIFI_EVENT_STA_DISCONNECTED) {
    if (s_wifi_events) {
      xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
    esp_wifi_connect();
  } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    if (s_wifi_events) {
      xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
  }
}

void on_esp_now_recv(const esp_now_recv_info_t *recv_info, const uint8_t *data,
                     int len) {
  (void)recv_info;
  if (len != sizeof(Node1Packet) || data == nullptr) {
    return;
  }

  Node1Packet pkt = {};
  std::memcpy(&pkt, data, sizeof(Node1Packet));
  int64_t now_us = esp_timer_get_time();

  portENTER_CRITICAL(&s_state_mux);
  s_node1_data = pkt;
  s_node1_has_data = true;
  s_node1_last_rx_us = now_us;
  portEXIT_CRITICAL(&s_state_mux);
}

bool init_wifi() {
  if (!HAS_SECRETS || std::strcmp(WIFI_SSID, "YOUR_WIFI_SSID") == 0) {
    ESP_LOGW(TAG, "secrets.h not configured; skipping Wi-Fi/Firebase");
    return false;
  }

  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    ret = nvs_flash_init();
  }
  if (ret != ESP_OK) {
    return false;
  }

  s_wifi_events = xEventGroupCreate();
  esp_netif_init();
  esp_event_loop_create_default();
  esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  if (esp_wifi_init(&cfg) != ESP_OK) {
    return false;
  }

  esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                      &wifi_event_handler, nullptr, nullptr);
  esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                      &wifi_event_handler, nullptr, nullptr);

  wifi_config_t wifi_config = {};
  std::strncpy(reinterpret_cast<char *>(wifi_config.sta.ssid), WIFI_SSID,
               sizeof(wifi_config.sta.ssid) - 1);
  std::strncpy(reinterpret_cast<char *>(wifi_config.sta.password),
               WIFI_PASSWORD, sizeof(wifi_config.sta.password) - 1);

  esp_wifi_set_mode(WIFI_MODE_STA);
  esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
  esp_wifi_start();

  if (esp_now_init() != ESP_OK) {
    ESP_LOGE(TAG, "esp_now_init failed");
  } else if (esp_now_register_recv_cb(on_esp_now_recv) != ESP_OK) {
    ESP_LOGE(TAG, "esp_now_register_recv_cb failed");
  } else {
    uint8_t mac[6] = {};
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
      std::printf("NODE2_MAC:%02X:%02X:%02X:%02X:%02X:%02X\n", mac[0], mac[1],
                  mac[2], mac[3], mac[4], mac[5]);
      std::fflush(stdout);
    }
  }
  return true;
}

PipelineResult evaluate_fail_fast_pipeline(int64_t now_us, float distance_cm) {
  Node1Packet node1 = {};
  bool has_data = false;
  int64_t last_rx_us = 0;
  AiState ai = {};

  portENTER_CRITICAL(&s_state_mux);
  node1 = s_node1_data;
  has_data = s_node1_has_data;
  last_rx_us = s_node1_last_rx_us;
  ai = s_ai_state;
  portEXIT_CRITICAL(&s_state_mux);

  // 1. Connection status (Node_01 updated within 10s)
  if (!has_data || (now_us - last_rx_us) > NODE_OFFLINE_TIMEOUT_US) {
    return {false, "NODE_OFFLINE"};
  }
  // 2. Day/Night check (ldr_percent >= MIN_LDR_PERCENT)
  if (node1.ldr_percent < MIN_LDR_PERCENT) {
    return {false, "NIGHT_TIME"};
  }
  // 3. Motion detection (pir == 1) — [TEST] Uncomment for production
  // if (node1.pir != 1) {
  //   return {false, "NO_MOTION"};
  // }
  // 4. AI confirmation (bird_detected == true && confidence >= MIN_AI_CONFIDENCE)
  if (!ai.bird_detected || ai.confidence < MIN_AI_CONFIDENCE) {
    return {false, "NO_BIRD"};
  }
  // 5. Safe distance (distance_cm >= 30.0 cm or -1 out of range)
  if (distance_cm >= 0.0f && distance_cm < SAFE_DISTANCE_CM) {
    return {false, "UNSAFE_DISTANCE"};
  }
  // 6. Operating temperature (temp < MAX_TEMP_C)
  if (node1.temp >= MAX_TEMP_C) {
    return {false, "OVERHEAT"};
  }

  return {true, "READY_TO_ACTIVATE"};
}

void push_to_firebase(float distance_cm, bool is_safe, bool should_work,
                      const char *reason, float bus_v, float curr_ma,
                      float pwr_mw, int uptime_sec) {
  if (!s_wifi_events ||
      (xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT) == 0) {
    std::printf("FB:WAIT_WIFI\n");
    std::fflush(stdout);
    return;
  }

  const char *turret_state = "STANDBY";
  const char *safety_status = "SAFE";
  float pan_deg = 90.0f;
  float tilt_deg = 0.0f;
  bool laser_on = false;

  portENTER_CRITICAL(&s_state_mux);
  turret_state = s_turret_state;
  safety_status = s_safety_status;
  pan_deg = s_pan_deg;
  tilt_deg = s_tilt_deg;
  laser_on = s_laser_on;
  portEXIT_CRITICAL(&s_state_mux);

  char url[256];
  if (std::strlen(FIREBASE_AUTH) > 0) {
    std::snprintf(url, sizeof(url), "%s/live_status/Node_02.json?auth=%s",
                  FIREBASE_DATABASE_URL, FIREBASE_AUTH);
  } else {
    std::snprintf(url, sizeof(url), "%s/live_status/Node_02.json",
                  FIREBASE_DATABASE_URL);
  }

  float rounded_cm = std::round(distance_cm * 10.0f) / 10.0f;
  char payload[512];
  std::snprintf(
      payload, sizeof(payload),
      "{\"uptime_sec\":%d,"
      "\"sensors\":{\"distance_cm\":%.1f,"
      "\"ina219\":{\"bus_voltage_v\":%.2f,\"current_ma\":%.1f,"
      "\"power_mw\":%.1f}},"
      "\"decision\":{\"should_work\":%s,\"is_safe\":%s,"
      "\"safety_status\":\"%s\",\"reason\":\"%s\"},"
      "\"turret\":{\"state\":\"%s\",\"pan_deg\":%.1f,\"tilt_deg\":%.1f,"
      "\"laser_on\":%s}}",
      uptime_sec, rounded_cm, bus_v, curr_ma, pwr_mw,
      should_work ? "true" : "false", is_safe ? "true" : "false",
      safety_status, reason, turret_state, pan_deg, tilt_deg,
      laser_on ? "true" : "false");

  esp_http_client_config_t http_cfg = {};
  http_cfg.url = url;
  http_cfg.method = HTTP_METHOD_PUT;
  http_cfg.timeout_ms = 4000;
  http_cfg.crt_bundle_attach = esp_crt_bundle_attach;

  esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
  if (!client) {
    std::printf("FB:INIT_FAIL\n");
    std::fflush(stdout);
    return;
  }

  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, payload, std::strlen(payload));
  esp_err_t err = esp_http_client_perform(client);
  if (err != ESP_OK) {
    std::printf("FB:HTTP_ERR=0x%x\n", err);
  } else {
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
      std::printf("FB:HTTP_STATUS=%d\n", status);
    }
  }
  std::fflush(stdout);
  esp_http_client_cleanup(client);
}

void sensor_gateway_task(void *arg) {
  bool sensor_ok = init_i2c_and_vl53l0x();
  bool ina_ok = init_i2c_and_ina219();
  bool wifi_ok = init_wifi();

  if (!sensor_ok && !ina_ok && !wifi_ok) {
    ESP_LOGW(TAG, "No sensors or Wi-Fi active; gateway task exiting.");
    vTaskDelete(nullptr);
    return;
  }

  // Silence runtime logs on UART0 so RES:NONE / RES:PIGEON lines stay clean
  esp_log_level_set(TAG, ESP_LOG_NONE);

  float last_distance_cm = -1.0f;
  float bus_v = 0.0f;
  float curr_ma = 0.0f;
  float pwr_mw = 0.0f;
  int64_t last_publish_us = 0;
  int vl_fail_streak = 0;

  while (true) {
    if (sensor_ok) {
      bool read_ok = false;
      last_distance_cm = read_vl53l0x_cm(last_distance_cm, &read_ok);
      if (read_ok) {
        vl_fail_streak = 0;
      } else if (++vl_fail_streak >= 3) {
        // Auto-recover VL53L0X if I2C glitched or brownout reset the chip
        vl_fail_streak = 0;
        vl53l0x_configure();
      }
    }
    if (ina_ok) {
      read_ina219(&bus_v, &curr_ma, &pwr_mw);
    }

    int64_t now_us = esp_timer_get_time();
    PipelineResult eval = evaluate_fail_fast_pipeline(now_us, last_distance_cm);

    portENTER_CRITICAL(&s_state_mux);
    s_latest_distance_cm = last_distance_cm;
    s_should_work = eval.should_work;
    s_servo_voltage_v = bus_v;
    s_servo_current_ma = curr_ma;
    s_servo_power_mw = pwr_mw;
    portEXIT_CRITICAL(&s_state_mux);

    if ((now_us - last_publish_us) >= (PUBLISH_INTERVAL_MS * 1000LL)) {
      last_publish_us = now_us;

      std::printf("STATUS:{\"should_work\":%s,\"reason\":\"%s\"}\n",
                  eval.should_work ? "true" : "false", eval.reason);
      std::fflush(stdout);

      if (wifi_ok) {
        bool is_safe =
            (last_distance_cm < 0.0f || last_distance_cm >= SAFE_DISTANCE_CM);
        int uptime_sec = static_cast<int>(now_us / 1000000LL);
        push_to_firebase(last_distance_cm, is_safe, eval.should_work,
                         eval.reason, bus_v, curr_ma, pwr_mw, uptime_sec);
      }
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

} // namespace

void start_sensor_gateway(void) {
  xTaskCreatePinnedToCore(sensor_gateway_task, "sensor_gateway", 8 * 1024,
                          nullptr, 3, nullptr, 0);
}

void update_ai_detection(bool bird_detected, float confidence) {
  portENTER_CRITICAL(&s_state_mux);
  s_ai_state.bird_detected = bird_detected;
  s_ai_state.confidence = confidence;
  portEXIT_CRITICAL(&s_state_mux);
}

float get_latest_distance_cm(void) {
  portENTER_CRITICAL(&s_state_mux);
  float d = s_latest_distance_cm;
  portEXIT_CRITICAL(&s_state_mux);
  return d;
}

bool get_gateway_should_work(void) {
  portENTER_CRITICAL(&s_state_mux);
  bool w = s_should_work;
  portEXIT_CRITICAL(&s_state_mux);
  return w;
}

void get_servo_power_status(float *out_voltage_v, float *out_current_ma,
                            float *out_power_mw) {
  portENTER_CRITICAL(&s_state_mux);
  if (out_voltage_v)
    *out_voltage_v = s_servo_voltage_v;
  if (out_current_ma)
    *out_current_ma = s_servo_current_ma;
  if (out_power_mw)
    *out_power_mw = s_servo_power_mw;
  portEXIT_CRITICAL(&s_state_mux);
}

void update_turret_telemetry(const char *turret_state,
                             const char *safety_status, float pan_deg,
                             float tilt_deg, bool laser_on) {
  portENTER_CRITICAL(&s_state_mux);
  if (turret_state)
    s_turret_state = turret_state;
  if (safety_status)
    s_safety_status = safety_status;
  s_pan_deg = pan_deg;
  s_tilt_deg = tilt_deg;
  s_laser_on = laser_on;
  portEXIT_CRITICAL(&s_state_mux);
}
