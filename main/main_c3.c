// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "driver/temperature_sensor.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "audio_output.h"
#include "audio_receiver.h"
#include "hap.h"
#include "iot_board.h"
#include "mdns_airplay.h"
#include "playback_control.h"
#include "ptp_clock.h"
#include "rtsp_server.h"
#include "settings.h"
#include "update_c3.h"
#include "wifi.h"

#define STATUS_PERIOD_MS 5000

// setup_board.py follows the log, so it depends on the wording of AIRPLAY
// READY, MEM running, NO WIFI SAVED and the Wi-Fi messages in wifi_c3.c.
static const char *TAG = "main_c3";

static void log_memory(const char *stage) {
  ESP_LOGI(TAG, "MEM %-12s free=%6u largest=%6u lowest=%6u", stage,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
}

static void init_nvs(void) {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
      err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(err);
}

static void join_wifi(void) {
  while (!wifi_start_sta()) {
    ESP_LOGE(TAG, "NO WIFI SAVED: run setup_board.py over USB");
    vTaskDelay(pdMS_TO_TICKS(5000));
  }
  wifi_wait_connected(0);
}

static void log_status_forever(void) {
  temperature_sensor_handle_t chip = NULL;
  const temperature_sensor_config_t range =
      TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
  if (temperature_sensor_install(&range, &chip) != ESP_OK ||
      temperature_sensor_enable(chip) != ESP_OK) {
    ESP_LOGW(TAG, "No chip temperature");
    chip = NULL;
  }
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(STATUS_PERIOD_MS));
    log_memory("running");
    float celsius;
    if (chip && temperature_sensor_get_celsius(chip, &celsius) == ESP_OK) {
      ESP_LOGI(TAG, "TEMP %d C", (int)(celsius + 0.5f));
    }
  }
}

void app_main(void) {
  ESP_LOGW(TAG, "Boot: reset reason %d", (int)esp_reset_reason());
  init_nvs();
  update_c3_boot_check();
  ESP_ERROR_CHECK(settings_init());
  ESP_ERROR_CHECK(playback_control_init());
  ESP_ERROR_CHECK(iot_board_init());
  join_wifi();

  ESP_ERROR_CHECK(ptp_clock_init());
  ESP_ERROR_CHECK(hap_init());
  ESP_ERROR_CHECK(audio_receiver_init());
  ESP_ERROR_CHECK(audio_output_init());
  mdns_airplay_init();
  audio_output_start();
  ESP_ERROR_CHECK(rtsp_server_start());
  playback_control_set_source(PLAYBACK_SOURCE_AIRPLAY);
  log_memory("ready");
  ESP_LOGI(TAG, "AIRPLAY READY");
  log_status_forever();
}
