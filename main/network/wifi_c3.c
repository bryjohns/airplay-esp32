// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Leaner than wifi.c: the hotspot runs only during set-up, never with AirPlay.
#include "wifi.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "rtsp_server.h"
#include "settings.h"
#include "update_c3.h"

#define CONNECTED_BIT    BIT0
#define RETRY_DELAY_US   500000
#define FAILS_PER_POWER  3
#define TX_POWER_FULL    80 // 20 dBm, in 0.25 dBm steps
#define TX_POWER_REDUCED 34 // 8.5 dBm
/* The scan before joining can miss the nearest access point, and the driver
 * never moves by itself. */
#define LOOK_PERIOD_US  (30 * 1000000LL)
#define POOR_RSSI       (-67)
#define BETTER_BY       8 // dB
#define LOOK_MAX_APS    8
#define MOVE_BACKOFF_US (3600 * 1000000LL)

static const char *TAG = "wifi";
static EventGroupHandle_t s_events;
static esp_netif_t *s_netif;
static esp_timer_handle_t s_retry;
static int s_fails;
static int s_last_reason;
static bool s_reduced_power;
static uint32_t s_drops;
static enum { STAYING, LEAVING, JOINING } s_move;
static uint8_t s_move_to[6];
static int64_t s_look_after_us;

/* Connecting is refused while a scan runs, and no event follows. */
static void retry_connect(void *arg) {
  (void)arg;
  if (esp_wifi_connect() != ESP_OK) {
    esp_timer_start_once(s_retry, RETRY_DELAY_US);
  }
}

static bool in_use(void) {
  return rtsp_server_busy() || update_c3_active();
}

static void look_for_better(void *arg) {
  (void)arg;
  static wifi_ap_record_t ap; // outlives this call: the scan uses its name
  if (in_use() || esp_timer_get_time() < s_look_after_us ||
      esp_wifi_sta_get_ap_info(&ap) != ESP_OK || ap.rssi >= POOR_RSSI) {
    return;
  }
  const wifi_scan_config_t scan = {.ssid = ap.ssid};
  esp_wifi_scan_start(&scan, false);
}

static void move_to_better(void) {
  wifi_ap_record_t now;
  static wifi_ap_record_t found[LOOK_MAX_APS];
  uint16_t n = LOOK_MAX_APS;
  if (esp_wifi_scan_get_ap_records(&n, found) != ESP_OK) {
    esp_wifi_clear_ap_list();
    return;
  }
  if (in_use() || esp_wifi_sta_get_ap_info(&now) != ESP_OK) {
    return;
  }
  const wifi_ap_record_t *best = NULL;
  for (uint16_t i = 0; i < n; i++) {
    if (found[i].authmode == now.authmode &&
        (!best || found[i].rssi > best->rssi)) {
      best = &found[i];
    }
  }
  if (!best || best->rssi < now.rssi + BETTER_BY ||
      memcmp(best->bssid, now.bssid, sizeof(now.bssid)) == 0) {
    return;
  }
  ESP_LOGW(TAG, "Moving from channel %d (%d dBm) to channel %d (%d dBm)",
           now.primary, now.rssi, best->primary, best->rssi);
  memcpy(s_move_to, best->bssid, sizeof(s_move_to));
  s_move = LEAVING;
  if (esp_wifi_disconnect() != ESP_OK) {
    s_move = STAYING;
  }
}

// NULL allows any access point.
static void pin_access_point(const uint8_t *bssid) {
  wifi_config_t cfg;
  if (esp_wifi_get_config(WIFI_IF_STA, &cfg) != ESP_OK) {
    return;
  }
  cfg.sta.bssid_set = bssid != NULL;
  if (bssid) {
    memcpy(cfg.sta.bssid, bssid, sizeof(cfg.sta.bssid));
  }
  esp_wifi_set_config(WIFI_IF_STA, &cfg);
}

void wifi_get_health(wifi_health_t *out) {
  wifi_ap_record_t ap = {0};
  esp_wifi_sta_get_ap_info(&ap);
  out->rssi = ap.rssi;
  out->channel = ap.primary;
  out->drops = s_drops;
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void)arg;
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    const wifi_event_sta_disconnected_t *d = data;
    const bool was_connected =
        (xEventGroupClearBits(s_events, CONNECTED_BIT) & CONNECTED_BIT) != 0;
    if (s_move == LEAVING) {
      s_move = JOINING;
      pin_access_point(s_move_to);
      retry_connect(NULL);
      return;
    }
    if (s_move == JOINING) {
      ESP_LOGW(TAG, "Could not move, going back");
      s_look_after_us = esp_timer_get_time() + MOVE_BACKOFF_US;
      s_move = STAYING;
    }
    s_drops += was_connected;
    pin_access_point(NULL);
    s_fails++;
    s_last_reason = d->reason;
    ESP_LOGW(TAG, "Not connected: reason %d, rssi %d, attempt %d", d->reason,
             d->rssi, s_fails);
    // Many "SuperMini" boards cannot join at full power because of their
    // antenna layout, and others need it for range.
    if (s_fails % FAILS_PER_POWER == 0) {
      s_reduced_power = !s_reduced_power;
      esp_wifi_set_max_tx_power(s_reduced_power ? TX_POWER_REDUCED
                                                : TX_POWER_FULL);
      ESP_LOGW(TAG, "Trying %s transmit power",
               s_reduced_power ? "reduced" : "full");
    }
    esp_timer_start_once(s_retry, RETRY_DELAY_US);
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
    if (xEventGroupGetBits(s_events) & CONNECTED_BIT) {
      move_to_better();
    } else {
      esp_wifi_clear_ap_list();
    }
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    const ip_event_got_ip_t *e = data;
    wifi_ap_record_t ap = {0};
    esp_wifi_sta_get_ap_info(&ap);
    ESP_LOGI(TAG, "Got IP: " IPSTR " rssi=%d channel=%d power=%s",
             IP2STR(&e->ip_info.ip), ap.rssi, ap.primary,
             s_reduced_power ? "reduced" : "full");
    s_fails = 0;
    s_last_reason = 0;
    s_move = STAYING;
    xEventGroupSetBits(s_events, CONNECTED_BIT);
  }
}

static void init_driver(void) {
  if (s_events) {
    return;
  }
  s_events = xEventGroupCreate();
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  s_netif = esp_netif_create_default_wifi_sta();
  wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&init));
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
}

bool wifi_start_sta(void) {
  char ssid[33] = {0};
  char password[65] = {0};
  if (settings_get_wifi_ssid(ssid, sizeof(ssid)) != ESP_OK || !ssid[0]) {
    return false;
  }
  settings_get_wifi_password(password, sizeof(password));

  init_driver();
  char name[65];
  settings_get_device_name(name, sizeof(name));
  wifi_set_hostname(name);

  const esp_timer_create_args_t timer = {.callback = retry_connect,
                                         .name = "wifi_retry"};
  ESP_ERROR_CHECK(esp_timer_create(&timer, &s_retry));
  const esp_timer_create_args_t look = {.callback = look_for_better,
                                        .name = "wifi_look"};
  esp_timer_handle_t look_timer;
  ESP_ERROR_CHECK(esp_timer_create(&look, &look_timer));
  ESP_ERROR_CHECK(esp_timer_start_periodic(look_timer, LOOK_PERIOD_US));
  ESP_ERROR_CHECK(
      esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                             on_event, NULL));

  wifi_config_t cfg = {.sta = {.scan_method = WIFI_ALL_CHANNEL_SCAN,
                               .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
                               .sae_pwe_h2e = WPA3_SAE_PWE_BOTH}};
  // Not strings: a full-length name or password has no terminator.
  memcpy(cfg.sta.ssid, ssid, strnlen(ssid, sizeof(cfg.sta.ssid)));
  memcpy(cfg.sta.password, password,
         strnlen(password, sizeof(cfg.sta.password)));
  cfg.sta.threshold.authmode =
      password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
  ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
  ESP_ERROR_CHECK(esp_wifi_start());
  return true;
}

void wifi_start_hotspot(const char *ssid) {
  init_driver();
  if (s_retry) {
    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event);
    esp_timer_stop(s_retry);
    ESP_ERROR_CHECK(esp_wifi_stop());
  }
  esp_netif_create_default_wifi_ap();
  wifi_config_t cfg = {
      .ap = {.max_connection = 2, .authmode = WIFI_AUTH_OPEN, .channel = 1}};
  strlcpy((char *)cfg.ap.ssid, ssid, sizeof(cfg.ap.ssid));
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA)); // STA to scan with
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &cfg));
  ESP_ERROR_CHECK(esp_wifi_start());
  esp_wifi_set_max_tx_power(TX_POWER_REDUCED); // the phone is close
}

int wifi_last_failure(void) {
  return s_last_reason;
}

bool wifi_wait_connected(uint32_t timeout_ms) {
  TickType_t ticks = timeout_ms ? pdMS_TO_TICKS(timeout_ms) : portMAX_DELAY;
  return xEventGroupWaitBits(s_events, CONNECTED_BIT, pdFALSE, pdFALSE, ticks) &
         CONNECTED_BIT;
}

void wifi_get_mac_str(char *mac_str, size_t len) {
  uint8_t m[6];
  esp_read_mac(m, ESP_MAC_WIFI_STA);
  snprintf(mac_str, len, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2],
           m[3], m[4], m[5]);
}

void wifi_set_hostname(const char *device_name) {
  char hostname[32];
  settings_device_name_to_hostname(device_name, hostname, sizeof(hostname));
  esp_netif_set_hostname(s_netif, hostname);
}
