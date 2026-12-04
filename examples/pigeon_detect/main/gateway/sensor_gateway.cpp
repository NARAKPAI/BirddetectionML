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

// I2C & VL53L0X configuration (matches sensor_gateway/gateway.ino)
constexpr i2c_port_t I2C_PORT = I2C_NUM_0;
constexpr int SDA_PIN = 20;
constexpr int SCL_PIN = 21;
constexpr uint32_t I2C_FREQ_HZ = 400000;
constexpr uint8_t VL53L0X_ADDR = 0x29;

// VL53L0X registers
constexpr uint8_t REG_SYSRANGE_START = 0x00;
constexpr uint8_t REG_SYSTEM_INTERRUPT_CLEAR = 0x0B;
constexpr uint8_t REG_RESULT_INTERRUPT_STATUS = 0x13;
constexpr uint8_t REG_RESULT_RANGE_STATUS = 0x14;
constexpr uint8_t REG_IDENTIFICATION_MODEL_ID = 0xC0;

constexpr uint32_t PUBLISH_INTERVAL_MS = 2000;
constexpr int64_t NODE_OFFLINE_TIMEOUT_US = 10LL * 1000LL * 1000LL;
constexpr float MIN_LDR_PERCENT = 30.0f;
constexpr float MIN_AI_CONFIDENCE = 70.0f;
constexpr float SAFE_DISTANCE_CM = 30.0f;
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

  uint8_t model_id = 0;
  if (i2c_read_reg(REG_IDENTIFICATION_MODEL_ID, &model_id) != ESP_OK ||
      model_id != 0xEE) {
    ESP_LOGW(TAG, "VL53L0X not detected on SDA=%d SCL=%d (id=0x%02X)", SDA_PIN,
             SCL_PIN, model_id);
    return false;
  }

  // Standard 2V8 + I2C setup and continuous back-to-back ranging
  i2c_write_reg(0x88, 0x00);
  i2c_write_reg(0x80, 0x01);
  i2c_write_reg(0xFF, 0x01);
  i2c_write_reg(0x00, 0x00);
  i2c_read_reg(0x91, &s_stop_variable);
  i2c_write_reg(0x00, 0x01);
  i2c_write_reg(0xFF, 0x00);
  i2c_write_reg(0x80, 0x00);

  // Start continuous ranging
  i2c_write_reg(0x80, 0x01);
  i2c_write_reg(0xFF, 0x01);
  i2c_write_reg(0x00, 0x00);
  i2c_write_reg(0x91, s_stop_variable);
  i2c_write_reg(0x00, 0x01);
  i2c_write_reg(0xFF, 0x00);
  i2c_write_reg(0x80, 0x00);
  i2c_write_reg(REG_SYSRANGE_START, 0x02);

  ESP_LOGI(TAG, "VL53L0X initialized (SDA=%d, SCL=%d)", SDA_PIN, SCL_PIN);
  return true;
}

float read_vl53l0x_cm(float previous_cm) {
  uint8_t intr = 0;
  if (i2c_read_reg(REG_RESULT_INTERRUPT_STATUS, &intr) != ESP_OK) {
    return previous_cm;
  }
  if ((intr & 0x07) == 0) {
    return previous_cm;
  }

  uint8_t data[12] = {};
  if (i2c_read_bytes(REG_RESULT_RANGE_STATUS, data, sizeof(data)) != ESP_OK) {
    return previous_cm;
  }
  i2c_write_reg(REG_SYSTEM_INTERRUPT_CLEAR, 0x01);

  uint8_t range_status = (data[0] & 0x78) >> 3;
  uint16_t range_mm = static_cast<uint16_t>((data[10] << 8) | data[11]);

  if (range_status == 4 || range_mm == 0 || range_mm > 2000) {
    return -1.0f;
  }
  return static_cast<float>(range_mm) / 10.0f;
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
  // 2. Day/Night check (ldr_percent >= 30.0%)
  if (node1.ldr_percent < MIN_LDR_PERCENT) {
    return {false, "NIGHT_TIME"};
  }
  // 3. Motion detection (pir == 1)
  if (node1.pir != 1) {
    return {false, "NO_MOTION"};
  }
  // 4. AI confirmation (bird_detected == true && confidence >= 70%)
  if (!ai.bird_detected || ai.confidence < MIN_AI_CONFIDENCE) {
    return {false, "NO_BIRD"};
  }
  // 5. Safe distance (distance_cm >= 30.0 cm or -1 out of range)
  if (distance_cm >= 0.0f && distance_cm < SAFE_DISTANCE_CM) {
    return {false, "UNSAFE_DISTANCE"};
  }
  // 6. Operating temperature (temp < 45.0 C)
  if (node1.temp >= MAX_TEMP_C) {
    return {false, "OVERHEAT"};
  }

  return {true, "READY_TO_ACTIVATE"};
}

void push_to_firebase(float distance_cm, bool is_safe, int uptime_sec) {
  if (!s_wifi_events ||
      (xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT) == 0) {
    return;
  }

  char url[256];
  if (std::strlen(FIREBASE_AUTH) > 0) {
    std::snprintf(url, sizeof(url), "%s/live_status/Node_02.json?auth=%s",
                  FIREBASE_DATABASE_URL, FIREBASE_AUTH);
  } else {
    std::snprintf(url, sizeof(url), "%s/live_status/Node_02.json",
                  FIREBASE_DATABASE_URL);
  }

  float rounded_cm = std::round(distance_cm * 10.0f) / 10.0f;
  char payload[128];
  std::snprintf(payload, sizeof(payload),
                "{\"distance_cm\":%.1f,\"is_safe\":%s,\"uptime_sec\":%d}",
                rounded_cm, is_safe ? "true" : "false", uptime_sec);

  esp_http_client_config_t http_cfg = {};
  http_cfg.url = url;
  http_cfg.method = HTTP_METHOD_PUT;
  http_cfg.timeout_ms = 4000;
  http_cfg.crt_bundle_attach = esp_crt_bundle_attach;

  esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
  if (!client) {
    return;
  }

  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, payload, std::strlen(payload));
  esp_http_client_perform(client);
  esp_http_client_cleanup(client);
}

void sensor_gateway_task(void *arg) {
  bool sensor_ok = init_i2c_and_vl53l0x();
  bool wifi_ok = init_wifi();

  if (!sensor_ok && !wifi_ok) {
    ESP_LOGW(TAG, "Neither VL53L0X nor Wi-Fi is active; gateway task exiting.");
    vTaskDelete(nullptr);
    return;
  }

  // Silence runtime logs on UART0 so RES:NONE / RES:PIGEON lines stay clean
  esp_log_level_set(TAG, ESP_LOG_NONE);

  float last_distance_cm = -1.0f;
  int64_t last_publish_us = 0;

  while (true) {
    if (sensor_ok) {
      last_distance_cm = read_vl53l0x_cm(last_distance_cm);
    }

    int64_t now_us = esp_timer_get_time();
    if ((now_us - last_publish_us) >= (PUBLISH_INTERVAL_MS * 1000LL)) {
      last_publish_us = now_us;

      PipelineResult eval = evaluate_fail_fast_pipeline(now_us, last_distance_cm);
      std::printf("STATUS:{\"should_work\":%s,\"reason\":\"%s\"}\n",
                  eval.should_work ? "true" : "false", eval.reason);
      std::fflush(stdout);

      if (wifi_ok) {
        bool is_safe =
            (last_distance_cm < 0.0f || last_distance_cm >= SAFE_DISTANCE_CM);
        int uptime_sec = static_cast<int>(now_us / 1000000LL);
        push_to_firebase(last_distance_cm, is_safe, uptime_sec);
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
