// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Firmware updates over Wi-Fi, on the RTSP server's task, so that nobody can
// start playing halfway through one:
//
//   speaker: "C3UP2 <nonce> <app sha256> <slot> <playing> <health> <name>\n",
//            health being key=value,key=value
//   sender:  update_request_t, MAC over nonce | size | sha256
//   speaker: "GO\n", or "NO <reason>\n"
//   sender:  the image
//   speaker: "OK\n" and restarts, or "NO <reason>\n"
#include "update_c3.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

#include "audio_receiver.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "settings.h"
#include "sodium.h"
#include "wifi.h"

#define UPDATE_PORT        3232
#define NONCE_LEN          16
#define KEY_LEN            crypto_auth_hmacsha256_KEYBYTES
#define CHUNK              4096
#define REQUEST_TIMEOUT_US (3 * 1000000LL)
#define STALL_TIMEOUT_US   (15 * 1000000LL)
#define CONFIRM_TIMEOUT_US (120 * 1000000LL)

typedef struct __attribute__((packed)) {
  struct __attribute__((packed)) {
    uint8_t nonce[NONCE_LEN]; // filled in here, not sent
    uint32_t size;            // network byte order
    uint8_t sha256[crypto_hash_sha256_BYTES];
  } what;
  uint8_t mac[crypto_auth_hmacsha256_BYTES];
} update_request_t;

static const char *TAG = "update";
static int s_listen = -1;
static esp_timer_handle_t s_rollback;
static bool s_active;

bool update_c3_active(void) {
  return __atomic_load_n(&s_active, __ATOMIC_ACQUIRE);
}

bool update_c3_claim(void) {
  return !__atomic_exchange_n(&s_active, true, __ATOMIC_ACQ_REL);
}

void update_c3_release(void) {
  __atomic_store_n(&s_active, false, __ATOMIC_RELEASE);
}

static void roll_back(void *arg) {
  (void)arg;
  ESP_LOGE(TAG, "New version did not get ready in time, going back");
  esp_ota_mark_app_invalid_rollback_and_reboot();
}

void update_c3_boot_check(void) {
  const esp_partition_t *running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  if (esp_ota_get_state_partition(running, &state) != ESP_OK ||
      state != ESP_OTA_IMG_PENDING_VERIFY) {
    return;
  }
  ESP_LOGW(TAG, "First boot of a new version in %s", running->label);
  const esp_timer_create_args_t args = {.callback = roll_back,
                                        .name = "rollback"};
  ESP_ERROR_CHECK(esp_timer_create(&args, &s_rollback));
  ESP_ERROR_CHECK(esp_timer_start_once(s_rollback, CONFIRM_TIMEOUT_US));
}

static void keep_this_version(void) {
  if (!s_rollback) {
    return;
  }
  esp_timer_stop(s_rollback);
  esp_timer_delete(s_rollback);
  s_rollback = NULL;
  ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
  ESP_LOGI(TAG, "New version works, keeping it");
}

void update_c3_open(void) {
  struct sockaddr_in addr = {.sin_family = AF_INET,
                             .sin_port = htons(UPDATE_PORT),
                             .sin_addr.s_addr = htonl(INADDR_ANY)};
  s_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s_listen < 0 ||
      bind(s_listen, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
      listen(s_listen, 1) < 0) {
    ESP_LOGE(TAG, "Cannot open port %d: errno %d", UPDATE_PORT, errno);
    if (s_listen >= 0) {
      close(s_listen);
    }
    s_listen = -1;
    return;
  }
  keep_this_version();
}

static bool load_key(uint8_t key[KEY_LEN]) {
  nvs_handle_t nvs;
  if (nvs_open("airplay", NVS_READONLY, &nvs) != ESP_OK) {
    return false;
  }
  size_t len = KEY_LEN;
  const esp_err_t err = nvs_get_blob(nvs, "update_key", key, &len);
  nvs_close(nvs);
  return err == ESP_OK && len == KEY_LEN;
}

static int receive(int sock, void *buf, size_t len, int64_t deadline) {
  const int64_t left = deadline - esp_timer_get_time();
  if (left <= 0) {
    return -1;
  }
  const struct timeval tv = {.tv_sec = left / 1000000,
                             .tv_usec = (suseconds_t)(left % 1000000)};
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  return recv(sock, buf, len, 0);
}

static void say(int sock, const char *line) {
  send(sock, line, strlen(line), 0);
}

static int read_socket(void *from, uint8_t *buf, size_t len) {
  return receive(*(const int *)from, buf, len,
                 esp_timer_get_time() + STALL_TIMEOUT_US);
}

const char *update_c3_write(uint32_t size, const uint8_t sha256[32],
                            update_c3_read_t read, void *from) {
  const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
  size_t left = size;
  uint8_t *buf = malloc(CHUNK);
  if (!buf) {
    return "out of memory";
  }
  esp_ota_handle_t ota;
  if (esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK) {
    free(buf);
    return "cannot open the spare slot";
  }

  crypto_hash_sha256_state sha;
  crypto_hash_sha256_init(&sha);
  const char *error = NULL;
  while (left > 0 && !error) {
    const int n = read(from, buf, MIN(left, CHUNK));
    if (n <= 0) {
      error = "connection lost";
    } else if (esp_ota_write(ota, buf, n) != ESP_OK) {
      error = "flash write failed";
    } else {
      crypto_hash_sha256_update(&sha, buf, n);
      left -= n;
    }
  }
  free(buf);

  uint8_t digest[crypto_hash_sha256_BYTES];
  crypto_hash_sha256_final(&sha, digest);
  if (!error && memcmp(digest, sha256, sizeof(digest)) != 0) {
    error = "the update arrived damaged";
  }
  if (error) {
    esp_ota_abort(ota);
    return error;
  }
  if (esp_ota_end(ota) != ESP_OK) {
    return "not a valid image";
  }
  return esp_ota_set_boot_partition(slot) == ESP_OK ? NULL
                                                    : "cannot switch slots";
}

static const char *serve(int sock, bool (*end_session)(void)) {
  update_request_t req;
  esp_fill_random(req.what.nonce, sizeof(req.what.nonce));

  char nonce[2 * NONCE_LEN + 1];
  sodium_bin2hex(nonce, sizeof(nonce), req.what.nonce, NONCE_LEN);
  char app[65];
  sodium_bin2hex(app, sizeof(app), esp_app_get_description()->app_elf_sha256,
                 32);
  char name[65];
  settings_get_device_name(name, sizeof(name));
  wifi_health_t wifi;
  wifi_get_health(&wifi);
  uint32_t lost, gap_ms;
  audio_receiver_get_losses(&lost, &gap_ms);
  char hello[320];
  snprintf(hello, sizeof(hello),
           "C3UP2 %s %s %s %d signal=%d,channel=%d,drops=%" PRIu32
           ",lost=%" PRIu32 ",gap_ms=%" PRIu32 ",memory=%u,up=%" PRIu32 " %s\n",
           nonce, app, esp_ota_get_running_partition()->label,
           audio_receiver_is_playing(), wifi.rssi, wifi.channel, wifi.drops,
           lost, gap_ms,
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
           (uint32_t)(esp_timer_get_time() / 1000000), name);
  say(sock, hello);

  uint8_t *in = (uint8_t *)&req.what.size;
  size_t want = sizeof(req) - NONCE_LEN;
  const int64_t deadline = esp_timer_get_time() + REQUEST_TIMEOUT_US;
  while (want > 0) {
    const int n = receive(sock, in, want, deadline);
    if (n <= 0) {
      return "no request";
    }
    in += n;
    want -= n;
  }

  uint8_t key[KEY_LEN];
  if (!load_key(key)) {
    return "this speaker has no update key, set it up over USB";
  }
  const bool genuine =
      crypto_auth_hmacsha256_verify(req.mac, (const uint8_t *)&req.what,
                                    sizeof(req.what), key) == 0;
  sodium_memzero(key, sizeof(key));
  if (!genuine) {
    return "wrong key";
  }
  if (audio_receiver_is_playing()) {
    return "playing";
  }
  if (!update_c3_claim()) {
    return "another update is running";
  }
  const char *error = "the phone is still connected, try again";
  if (end_session()) {
    say(sock, "GO\n");
    error = update_c3_write(ntohl(req.what.size), req.what.sha256, read_socket,
                            &sock);
  }
  if (error) {
    update_c3_release();
  }
  return error;
}

bool update_c3_wait(int rtsp_socket, bool (*end_session)(void)) {
  if (s_listen < 0) {
    return false;
  }
  fd_set ready;
  FD_ZERO(&ready);
  FD_SET(rtsp_socket, &ready);
  FD_SET(s_listen, &ready);
  if (select(MAX(rtsp_socket, s_listen) + 1, &ready, NULL, NULL, NULL) <= 0 ||
      !FD_ISSET(s_listen, &ready)) {
    return false;
  }
  const int sock = accept(s_listen, NULL, NULL);
  if (sock < 0) {
    return true;
  }
  const char *error = serve(sock, end_session);
  if (error) {
    char line[80];
    snprintf(line, sizeof(line), "NO %s\n", error);
    say(sock, line);
    ESP_LOGW(TAG, "Not updated: %s", error);
  } else {
    say(sock, "OK\n");
    ESP_LOGW(TAG, "Updated, restarting");
  }
  shutdown(sock, SHUT_RDWR);
  close(sock);
  if (!error) {
    vTaskDelay(pdMS_TO_TICKS(500)); // for the answer to leave
    esp_restart();
  }
  return true;
}
