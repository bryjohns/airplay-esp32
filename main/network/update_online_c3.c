// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Once a day, while nobody is connected, installs a newer GitHub release. Each
// has a text file for this chip, "<chip> <version> <size> <sha256>
// <signature>", signed by c3/publish_release.py over all that comes before the
// signature.
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "rtsp_server.h"
#include "sdkconfig.h"
#include "sodium.h"
#include "update_c3.h"

#define RELEASES      "https://github.com/bryjohns/airplay-esp32/releases/"
#define CHIP          CONFIG_IDF_TARGET
#define FIRST_LOOK_US (2 * 60LL * 1000000)
#define RETRY_US      (3600 * 1000000LL)
#define PERIOD_US     (24 * 3600LL * 1000000)
#define TIMEOUT_MS    8000
#define HTTP_BUFFER   2048 // GitHub redirects to addresses of about 1 KB
#define MAX_REDIRECTS 4
#define TASK_STACK    8192

static const uint8_t RELEASE_KEY[crypto_sign_PUBLICKEYBYTES] = {
    0x37, 0x78, 0x1E, 0x6B, 0x62, 0xD5, 0xC5, 0x66, 0x25, 0x04, 0xBC,
    0xC4, 0xD4, 0xF2, 0x6A, 0xD9, 0xC5, 0x28, 0x85, 0xAB, 0xF2, 0xB8,
    0x13, 0x6A, 0xB9, 0xA9, 0x0A, 0x4B, 0xB9, 0xC2, 0x03, 0x14};

typedef struct {
  char version[16];
  uint32_t size;
  uint8_t sha256[crypto_hash_sha256_BYTES];
} release_t;

static const char *TAG = "update";
static int64_t s_look_at = FIRST_LOOK_US;

static esp_http_client_handle_t get(const char *url) {
  const esp_http_client_config_t config = {
      .url = url,
      .crt_bundle_attach = esp_crt_bundle_attach,
      .timeout_ms = TIMEOUT_MS,
      .buffer_size = HTTP_BUFFER,
      .buffer_size_tx = HTTP_BUFFER,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  // A phone that connects needs this memory, and comes first.
  for (int i = 0; client && i <= MAX_REDIRECTS && !rtsp_server_busy(); i++) {
    if (esp_http_client_open(client, 0) != ESP_OK ||
        esp_http_client_fetch_headers(client) < 0) {
      break;
    }
    const int status = esp_http_client_get_status_code(client);
    if (status == HttpStatus_Ok) {
      return client;
    }
    if (status != HttpStatus_Found && status != HttpStatus_MovedPermanently) {
      ESP_LOGW(TAG, "%s: status %d", url, status);
      break;
    }
    esp_http_client_flush_response(client, NULL);
    if (esp_http_client_set_redirection(client) != ESP_OK) {
      break;
    }
  }
  if (client) {
    esp_http_client_cleanup(client);
  }
  return NULL;
}

static bool parse(char *text, release_t *out) {
  char *signature = strrchr(text, ' ');
  uint8_t bytes[crypto_sign_BYTES];
  size_t n = 0;
  if (!signature ||
      sodium_hex2bin(bytes, sizeof(bytes), signature + 1, strlen(signature + 1),
                     "\n", &n, NULL) != 0 ||
      n != sizeof(bytes) ||
      crypto_sign_verify_detached(bytes, (const uint8_t *)text,
                                  (size_t)(signature - text),
                                  RELEASE_KEY) != 0) {
    return false;
  }
  char chip[16], sha[2 * sizeof(out->sha256) + 1];
  return sscanf(text, "%15s %15s %" SCNu32 " %64s", chip, out->version,
                &out->size, sha) == 4 &&
         strcmp(chip, CHIP) == 0 &&
         sodium_hex2bin(out->sha256, sizeof(out->sha256), sha, strlen(sha),
                        NULL, &n, NULL) == 0 &&
         n == sizeof(out->sha256);
}

static bool read_latest(release_t *out) {
  esp_http_client_handle_t client =
      get(RELEASES "latest/download/" CHIP ".txt");
  if (!client) {
    return false;
  }
  char text[320];
  const int n = esp_http_client_read(client, text, sizeof(text) - 1);
  esp_http_client_cleanup(client);
  if (n <= 0) {
    return false;
  }
  text[n] = '\0';
  if (!parse(text, out)) {
    ESP_LOGE(TAG, "The release is not signed for this speaker");
    return false;
  }
  return true;
}

static bool is_newer(const char *version) {
  int a[3], b[3];
  if (sscanf(version, "%d.%d.%d", &a[0], &a[1], &a[2]) != 3 ||
      sscanf(esp_app_get_description()->version, "%d.%d.%d", &b[0], &b[1],
             &b[2]) != 3) {
    return false;
  }
  for (int i = 0; i < 3; i++) {
    if (a[i] != b[i]) {
      return a[i] > b[i];
    }
  }
  return false;
}

// A version that was rolled back would fail again.
static bool failed_before(const char *version) {
  const esp_partition_t *slot = esp_ota_get_last_invalid_partition();
  esp_app_desc_t app;
  const size_t n = strlen(version);
  return slot && esp_ota_get_partition_description(slot, &app) == ESP_OK &&
         strncmp(app.version, version, n) == 0 &&
         (app.version[n] == '\0' || app.version[n] == '-');
}

static int read_http(void *client, uint8_t *buf, size_t len) {
  return rtsp_server_busy()
             ? -1 // the phone comes first
             : esp_http_client_read(client, (char *)buf, (int)len);
}

static const char *look(void) {
  release_t latest;
  if (!read_latest(&latest)) {
    return "cannot read the latest release";
  }
  if (!is_newer(latest.version) || failed_before(latest.version)) {
    ESP_LOGI(TAG, "Nothing newer than %s online (%s)",
             esp_app_get_description()->version, latest.version);
    return NULL;
  }
  ESP_LOGW(TAG, "Installing %s", latest.version);
  char url[160];
  snprintf(url, sizeof(url), RELEASES "download/v%s/" CHIP ".bin",
           latest.version);
  esp_http_client_handle_t client = get(url);
  if (!client) {
    return "cannot download it";
  }
  const char *error =
      update_c3_write(latest.size, latest.sha256, read_http, client);
  esp_http_client_cleanup(client);
  if (!error) {
    ESP_LOGW(TAG, "Updated, restarting");
    esp_restart();
  }
  return error;
}

static void look_task(void *arg) {
  (void)arg;
  const char *error = look();
  if (error) {
    ESP_LOGW(TAG, "Not updated: %s", error);
    s_look_at = esp_timer_get_time() + RETRY_US;
  }
  update_c3_release();
  vTaskDelete(NULL);
}

void update_c3_look_online(void) {
  const int64_t now = esp_timer_get_time();
  if (now < s_look_at || rtsp_server_busy() || !update_c3_claim()) {
    return;
  }
  // Spread out, so that speakers do not all ask at once.
  s_look_at = now + PERIOD_US + (int64_t)(esp_random() % 3600U) * 1000000LL;
  if (xTaskCreate(look_task, "look_online", TASK_STACK, NULL, 4, NULL) !=
      pdPASS) {
    update_c3_release();
  }
}
