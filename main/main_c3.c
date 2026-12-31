// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "driver/gpio.h"
#include "driver/temperature_sensor.h"
#include "esp_attr.h"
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
#include "wifi_setup_c3.h"

#define STATUS_PERIOD_MS 5000
#define JOIN_TIMEOUT_MS  60000
#define BOOT_BUTTON      GPIO_NUM_9
#define BUTTON_POLL_MS   250
#define BUTTON_HOLD_MS   3000
#define SETUP_WANTED     0x5E7004A1U

// setup_board.py follows the log, so it depends on the wording of AIRPLAY
// READY, MEM running, WIFI SETUP and the Wi-Fi messages in wifi_c3.c.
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

// Survives a restart but not a power cut, which leaves noise in it.
static RTC_NOINIT_ATTR uint32_t s_setup_wanted;

static void join_wifi(void) {
  const bool wanted =
      s_setup_wanted == SETUP_WANTED && esp_reset_reason() == ESP_RST_SW;
  s_setup_wanted = 0;
  if (wanted || !wifi_start_sta() || !wifi_wait_connected(JOIN_TIMEOUT_MS)) {
    wifi_setup_run();
  }
}

static void restart_into_setup_if_held(void) {
  static uint32_t held_ms;
  held_ms = gpio_get_level(BOOT_BUTTON) ? 0 : held_ms + BUTTON_POLL_MS;
  if (held_ms < BUTTON_HOLD_MS) {
    return;
  }
  ESP_LOGW(TAG, "BOOT held: release it for Wi-Fi set-up");
  while (!gpio_get_level(BOOT_BUTTON)) { // held at a reset, it stops the start
    vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_MS));
  }
  s_setup_wanted = SETUP_WANTED;
  esp_restart();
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
  gpio_set_direction(BOOT_BUTTON, GPIO_MODE_INPUT);
  gpio_pullup_en(BOOT_BUTTON);
  for (;;) {
    for (int ms = 0; ms < STATUS_PERIOD_MS; ms += BUTTON_POLL_MS) {
      vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_MS));
      restart_into_setup_if_held();
    }
    log_memory("running");
    update_c3_look_online();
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
