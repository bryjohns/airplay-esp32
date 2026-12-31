// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_setup_c3.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "audio_output.h"
#include "cJSON.h"
#include "dns_server.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "settings.h"
#include "wifi.h"

#define SCAN_PERIOD_US (20 * 1000000LL)
#define GIVE_UP_US     (5 * 60LL * 1000000)
#define MAX_NETWORKS   20
#define BODY_MAX       512

extern const char s_page[] asm("_binary_wifi_setup_html_start");
static const char *TAG = "setup";
static SemaphoreHandle_t s_lock;
static cJSON *s_state;
static volatile bool s_saved;

static bool not_found(int reason) {
  return reason == WIFI_REASON_NO_AP_FOUND ||
         (reason >= WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY &&
          reason <= WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD);
}

static const char *describe(int reason) {
  if (not_found(reason)) {
    return "missing";
  }
  switch (reason) {
  case 0:
    return "";
  case WIFI_REASON_AUTH_EXPIRE:
  case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
  case WIFI_REASON_AUTH_FAIL:
  case WIFI_REASON_HANDSHAKE_TIMEOUT:
    return "password";
  default:
    return "other";
  }
}

/* Returns whether the network called wanted is there. */
static bool scan(const char *wanted) {
  if (esp_wifi_scan_start(NULL, true) != ESP_OK) {
    return false;
  }
  uint16_t n = MAX_NETWORKS;
  wifi_ap_record_t *found = calloc(n, sizeof(*found));
  if (!found || esp_wifi_scan_get_ap_records(&n, found) != ESP_OK) {
    esp_wifi_clear_ap_list();
    free(found);
    return false;
  }
  bool seen = false;
  cJSON *list = cJSON_CreateArray();
  for (int i = 0; i < n; i++) { // strongest first
    const char *ssid = (const char *)found[i].ssid;
    bool listed = !ssid[0];
    for (int j = 0; j < i && !listed; j++) {
      listed = strcmp(ssid, (const char *)found[j].ssid) == 0;
    }
    if (listed) {
      continue;
    }
    seen |= strcmp(ssid, wanted) == 0;
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "ssid", ssid);
    cJSON_AddNumberToObject(item, "signal", found[i].rssi);
    cJSON_AddBoolToObject(item, "open", found[i].authmode == WIFI_AUTH_OPEN);
    cJSON_AddItemToArray(list, item);
  }
  free(found);
  xSemaphoreTake(s_lock, portMAX_DELAY);
  cJSON_DeleteItemFromObject(s_state, "networks");
  cJSON_AddItemToObject(s_state, "networks", list);
  xSemaphoreGive(s_lock);
  return seen;
}

static esp_err_t send_page(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, s_page);
}

static esp_err_t send_state(httpd_req_t *req) {
  xSemaphoreTake(s_lock, portMAX_DELAY);
  char *json = cJSON_PrintUnformatted(s_state);
  xSemaphoreGive(s_lock);
  if (!json) {
    return httpd_resp_send_500(req);
  }
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  const esp_err_t err = httpd_resp_sendstr(req, json);
  cJSON_free(json);
  return err;
}

static bool password_fits(const char *password) {
  const size_t len = strlen(password);
  if (len != 64) {
    return len == 0 || (len >= 8 && len < 64);
  }
  for (size_t i = 0; i < len; i++) {
    if (!isxdigit((unsigned char)password[i])) {
      return false;
    }
  }
  return true;
}

// Without a password, the speaker stays on the network that it knows.
static bool save_network(const char *ssid, const char *password) {
  if (!password) {
    char saved[33];
    return settings_get_wifi_ssid(saved, sizeof(saved)) == ESP_OK &&
           strcmp(ssid, saved) == 0;
  }
  return password_fits(password) &&
         settings_set_wifi_credentials(ssid, password) == ESP_OK;
}

static bool save(const char *body) {
  cJSON *form = cJSON_Parse(body);
  const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(form, "name"));
  const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItem(form, "ssid"));
  const char *password =
      cJSON_GetStringValue(cJSON_GetObjectItem(form, "password"));
  const double plays = cJSON_GetNumberValue(cJSON_GetObjectItem(form, "plays"));
  const bool ok = name && ssid && name[0] && strlen(name) <= 63 &&
                  plays >= AUDIO_CHANNEL_STEREO &&
                  plays <= AUDIO_CHANNEL_RIGHT &&
                  save_network(ssid, password) &&
                  settings_set_device_name(name) == ESP_OK &&
                  settings_set_channel_mode((uint8_t)plays) == ESP_OK;
  cJSON_Delete(form);
  return ok;
}

static esp_err_t receive_form(httpd_req_t *req) {
  char body[BODY_MAX + 1];
  size_t got = 0;
  while (got < req->content_len && req->content_len <= BODY_MAX) {
    const int n = httpd_req_recv(req, body + got, req->content_len - got);
    if (n <= 0) {
      return ESP_FAIL;
    }
    got += (size_t)n;
  }
  body[got] = '\0';
  if (!save(body)) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Not saved");
  }
  s_saved = true;
  return httpd_resp_sendstr(req, "Saved");
}

static void serve(void) {
  esp_netif_ip_info_t ip;
  ESP_ERROR_CHECK(esp_netif_get_ip_info(
      esp_netif_get_handle_from_ifkey("WIFI_AP_DEF"), &ip));
  ESP_ERROR_CHECK(dns_server_start(ip.ip.addr));

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.uri_match_fn = httpd_uri_match_wildcard;
  config.lru_purge_enable = true;
  httpd_handle_t server;
  ESP_ERROR_CHECK(httpd_start(&server, &config));
  // Every other address gets the page too: that is what makes a phone open it.
  const httpd_uri_t handlers[] = {
      {.uri = "/save", .method = HTTP_POST, .handler = receive_form},
      {.uri = "/state", .method = HTTP_GET, .handler = send_state},
      {.uri = "/*", .method = HTTP_GET, .handler = send_page},
  };
  for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); i++) {
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &handlers[i]));
  }
}

void wifi_setup_run(void) {
  const int reason = wifi_last_failure();
  char name[65], ssid[33] = "", hotspot[33];
  settings_get_device_name(name, sizeof(name));
  settings_get_wifi_ssid(ssid, sizeof(ssid));
  uint8_t plays = AUDIO_CHANNEL_STEREO;
  settings_get_channel_mode(&plays);
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(hotspot, sizeof(hotspot), "Speaker Setup %02X%02X", mac[4], mac[5]);

  s_lock = xSemaphoreCreateMutex();
  s_state = cJSON_CreateObject();
  cJSON_AddStringToObject(s_state, "name", name);
  cJSON_AddStringToObject(s_state, "ssid", ssid);
  cJSON_AddNumberToObject(s_state, "plays", plays);
  cJSON_AddStringToObject(s_state, "problem", describe(reason));

  wifi_start_hotspot(hotspot);
  scan(ssid);
  serve();
  ESP_LOGW(TAG, "WIFI SETUP: join \"%s\" with a phone", hotspot);

  int64_t alone_since = esp_timer_get_time(), scanned = alone_since;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(500));
    const int64_t now = esp_timer_get_time();
    if (s_saved) {
      vTaskDelay(pdMS_TO_TICKS(1500)); // for the answer to reach the phone
      esp_restart();
    }
    wifi_sta_list_t phones;
    if (esp_wifi_ap_get_sta_list(&phones) == ESP_OK && phones.num > 0) {
      alone_since = now;
    } else if (now - scanned > SCAN_PERIOD_US) {
      // A scan leaves the hotspot's channel, which would drop a phone.
      const bool back = scan(ssid) && not_found(reason);
      scanned = now;
      if (back) {
        ESP_LOGW(TAG, "%s is back", ssid);
        esp_restart();
      }
    }
    if (ssid[0] && now - alone_since > GIVE_UP_US) {
      esp_restart();
    }
  }
}
