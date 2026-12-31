// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "rtsp_server.h"

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "audio_receiver.h"
#include "audio_output.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "rtsp_conn.h"
#include "rtsp_crypto.h"
#include "rtsp_handlers.h"
#include "rtsp_message.h"
#include "rtsp_rsa.h"

#include "ntp_clock.h"
#include "ptp_clock.h"
#include "playback_events.h"
#include "settings.h"
#include "dacp_client.h"
#include "update_c3.h"

static const char *TAG = "rtsp_server";

#define RTSP_BUFFER_INITIAL 4096
#ifdef CONFIG_SPIRAM
#define RTSP_BUFFER_PROBE 4096
#define RTSP_BUFFER_LARGE ((size_t)256 * 1024)
#else
#define RTSP_BUFFER_PROBE 1536
#define RTSP_BUFFER_LARGE ((size_t)12 * 1024)
#endif

#define CLIENT_STACK_SIZE 8192
// Passive probes only answer OPTIONS and GET /info (never SRP or SETUP). On
// no-PSRAM boards without classic RSA challenge-response, start unclaimed
// connections on a 4 KB stack and promote to CLIENT_STACK_SIZE after claiming
// frees the previous session.
#if defined(CONFIG_SPIRAM) || defined(CONFIG_AIRPLAY_CLASSIC)
#define PROBE_STACK_SIZE CLIENT_STACK_SIZE
#else
#define PROBE_STACK_SIZE 4096
#endif
#define SERVER_STACK_SIZE 4096

#define SLOT_EXIT_POLL_MS        20
#define SLOT_EXIT_TIMEOUT        150 // polls, 3 s
#define PROMOTE_TRIES            50  // polls, 1 s
#define UNCLAIMED_IDLE_TIMEOUT_S 5   // drop silent / lingering probes
#define UNCLAIMED_MAX_LIFETIME_S 15  // cap slow or looping probes

static int server_socket = -1;
static TaskHandle_t server_task_handle = NULL;
static bool server_running = false;

// RTSP tasks are restartable. Use dynamic TCB allocation so
// reconnect/start-stop paths cannot reuse static task memory before FreeRTOS
// idle finishes deletion.

// Client slot for tracking connections
typedef struct {
  rtsp_conn_t *conn;
  TaskHandle_t task;
  int socket;
  volatile bool should_stop;
  volatile bool is_old;  // Marked as old client being killed
  volatile bool claimed; // True once this connection starts/owns a session.
                         // Unclaimed connections are passive probes (e.g. the
                         // GET /info iOS sends on wake) and must not disturb
                         // the active session.
  bool is_probe;         // Running on PROBE_STACK_SIZE; promote on claim
  // Transferred from a promoting probe task to its full-stack client_task.
  uint8_t *handoff_buf;
  size_t handoff_len;
  size_t handoff_cap;
} client_slot_t;

static client_slot_t clients[2] = {0}; // Current and old
// The slot that owns the session. Written in claim_session() and
// promote_probe_slot() under s_slot_mutex, read by the volume API.
static volatile int current_slot = 0;
// Serializes claiming/promoting the session against server_task choosing a
// slot to reuse, and guards socket shutdown vs close.
static SemaphoreHandle_t s_slot_mutex = NULL;
static volatile bool s_promoting = false;

// Flag set by the play/pause button to tell the grace period loop
// to send a DACP resume command and keep waiting for reconnect.
static volatile bool s_resume_requested = false;

bool rtsp_server_busy(void) {
  return clients[0].task != NULL || clients[1].task != NULL;
}

// Public API for volume control
void airplay_set_volume(float volume_db) {
  client_slot_t *c = &clients[current_slot];
  rtsp_conn_t *conn = c->conn;
  if (conn && c->claimed && !c->is_old) {
    rtsp_conn_set_volume(conn, volume_db);
  }
}

int32_t airplay_get_volume_q15(void) {
  client_slot_t *c = &clients[current_slot];
  rtsp_conn_t *conn = c->conn;
  if (conn && c->claimed && !c->is_old) {
    return rtsp_conn_get_volume_q15(conn);
  }
  return 16384; // 50% volume for new clients
}

void rtsp_server_request_resume(void) {
  s_resume_requested = true;
}

uint16_t airplay_rtsp_port(void) {
  return settings_airplay_v1() ? 5000 : 7000;
}

// Helper to grow buffer
static uint8_t *grow_buffer(uint8_t *old_buf, size_t old_size, size_t new_size,
                            size_t data_len) {
  (void)old_size;
  uint8_t *new_buf =
      heap_caps_malloc(new_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!new_buf) {
    new_buf = malloc(new_size);
  }
  if (!new_buf) {
    return NULL;
  }
  if (old_buf && data_len > 0) {
    memcpy(new_buf, old_buf, data_len);
  }
  free(old_buf);
  return new_buf;
}

static bool ensure_buffer_space(uint8_t **buffer, size_t *buf_capacity,
                                size_t buf_len, size_t min_free) {
  // Keep 1 spare byte for process_rtsp_buffer's temporary NUL terminator.
  if (*buf_capacity > buf_len + min_free) {
    return true;
  }
  size_t new_cap = *buf_capacity;
  if (new_cap < RTSP_BUFFER_INITIAL) {
    new_cap = RTSP_BUFFER_INITIAL;
  } else if (new_cap < RTSP_BUFFER_LARGE) {
    new_cap = RTSP_BUFFER_LARGE;
  } else {
    return false;
  }
  if (new_cap <= buf_len + min_free && new_cap < RTSP_BUFFER_LARGE) {
    new_cap = RTSP_BUFFER_LARGE;
  }
  if (new_cap <= buf_len + min_free) {
    return false;
  }
  uint8_t *new_buf = grow_buffer(*buffer, *buf_capacity, new_cap, buf_len);
  if (!new_buf) {
    return false;
  }
  *buffer = new_buf;
  *buf_capacity = new_cap;
  return true;
}

static void client_task(void *pvParameters);
static void signal_old_client_stop(int old_slot);

// Detach and close the slot's socket under s_slot_mutex so another task
// cannot shutdown() a descriptor after lwIP has reused it.
static void close_slot_socket(client_slot_t *slot) {
  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  int fd = slot->socket;
  slot->socket = -1;
  xSemaphoreGive(s_slot_mutex);
  if (fd >= 0) {
    close(fd);
  }
}

// Clear slot metadata atomically right before vTaskDelete(NULL).
static void release_slot(client_slot_t *slot) {
  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  slot->conn = NULL;
  slot->socket = -1;
  slot->should_stop = false;
  slot->is_old = false;
  slot->claimed = false;
  slot->is_probe = false;
  slot->task = NULL;
  xSemaphoreGive(s_slot_mutex);
}

// Requests that only query the receiver and never start a session.
// buf is NUL-terminated at the header boundary by process_rtsp_buffer.
static bool request_is_passive(const uint8_t *buf) {
  const char *req = (const char *)buf;
  if (strncmp(req, "OPTIONS ", 8) == 0) {
    return true;
  }
  return strncmp(req, "GET /info", 9) == 0 && (req[9] == ' ' || req[9] == '?');
}

// Undo a claim before any request ran, so that this connection cleans up only
// after itself. An old client that is still going then has nobody to leave the
// global state to.
static void unclaim_session(client_slot_t *slot) {
  int old_idx = 1 - (int)(slot - clients);
  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  slot->claimed = false;
  s_promoting = false;
  if (clients[old_idx].task != NULL) {
    clients[old_idx].is_old = false;
    current_slot = old_idx;
  }
  xSemaphoreGive(s_slot_mutex);
}

// Called on the first non-passive request of a connection: this connection
// now owns the session, so the previous one is told to stop. Returns false if
// this connection must not take over: it is itself being stopped, or it needs
// the slot of a previous one that does not go.
static bool claim_session(client_slot_t *slot) {
  if (slot->claimed) {
    return true;
  }
  int idx = (int)(slot - clients);
  int old_idx = 1 - idx;

  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  if (slot->should_stop) {
    xSemaphoreGive(s_slot_mutex);
    return false;
  }
  slot->claimed = true;
  if (slot->is_probe) {
    s_promoting = true;
  }
  signal_old_client_stop(old_idx); // no-op if the other slot has no task
  current_slot = idx;
  xSemaphoreGive(s_slot_mutex);
  ESP_LOGI(TAG, "Slot %d claiming session", idx);

  // The old client's cleanup stops audio, NTP and PTP, which are global. Let
  // it finish before this connection's request runs, so it cannot undo the
  // new session's SETUP. Not a task handle comparison: a new task can be
  // given the same handle. is_old alone can be left set if we signal just as
  // the task exits, so stop waiting once the slot has no task either.
  int timeout = SLOT_EXIT_TIMEOUT;
  while (clients[old_idx].is_old && clients[old_idx].task != NULL) {
    if (timeout-- == 0) {
      ESP_LOGW(TAG, "Slot %d still cleaning up", old_idx);
      if (slot->is_probe) {
        unclaim_session(slot);
        return false;
      }
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(SLOT_EXIT_POLL_MS));
  }
  // Looking for an update takes the memory that a stream needs. It gives up
  // once somebody is connected.
  for (int i = 0;
       i < SLOT_EXIT_TIMEOUT && update_c3_active() && !slot->should_stop; i++) {
    vTaskDelay(pdMS_TO_TICKS(SLOT_EXIT_POLL_MS));
  }
  return true;
}

// Hand a probe connection that just claimed the session off to a full-stack
// client_task in the now-free other slot. Returns true if ownership moved (the
// caller must immediately vTaskDelete(NULL) without freeing socket/conn/buf).
static bool promote_probe_slot(client_slot_t *slot, uint8_t *buffer,
                               size_t buf_len, size_t buf_capacity) {
  int idx = (int)(slot - clients);
  int dst_idx = 1 - idx;
  client_slot_t *dst = &clients[dst_idx];

  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  if (slot->should_stop || !server_running || dst->task != NULL) {
    s_promoting = false;
    xSemaphoreGive(s_slot_mutex);
    return false;
  }

  dst->socket = slot->socket;
  dst->conn = slot->conn;
  dst->should_stop = false;
  dst->is_old = false;
  dst->claimed = true;
  dst->is_probe = false;
  dst->handoff_buf = buffer;
  dst->handoff_len = buf_len;
  dst->handoff_cap = buf_capacity;
  dst->task = NULL;

  // The idle task may still have to free the stack of the old client.
  BaseType_t task_ret = pdFAIL;
  for (int i = 0; i < PROMOTE_TRIES && task_ret != pdPASS; i++) {
    if (i > 0) {
      vTaskDelay(pdMS_TO_TICKS(SLOT_EXIT_POLL_MS));
    }
    task_ret = xTaskCreate(client_task, "rtsp_client", CLIENT_STACK_SIZE,
                           (void *)(intptr_t)dst_idx, 5, &dst->task);
  }
  if (task_ret != pdPASS) {
    ESP_LOGE(TAG, "Failed to promote probe to full client task");
    dst->socket = -1;
    dst->conn = NULL;
    dst->claimed = false;
    dst->handoff_buf = NULL;
    dst->handoff_len = 0;
    dst->handoff_cap = 0;
    dst->task = NULL;
    s_promoting = false;
    xSemaphoreGive(s_slot_mutex);
    return false;
  }

  current_slot = dst_idx;
  slot->socket = -1;
  slot->conn = NULL;
  slot->should_stop = false;
  slot->is_old = false;
  slot->claimed = false;
  slot->is_probe = false;
  slot->task = NULL;
  s_promoting = false;
  xSemaphoreGive(s_slot_mutex);
  return true;
}

// Choose the slot for a new connection. Caller holds s_slot_mutex. Never the
// session owner: a connection that has not claimed yet may be only a probe.
static int pick_slot_for_new_client(void) {
  for (int i = 0; i < 2; i++) {
    if (clients[i].task == NULL) {
      return i;
    }
  }
  for (int i = 0; i < 2; i++) {
    if (!clients[i].claimed) {
      return i; // a probe, or a client that has sent only passive requests
    }
  }
  for (int i = 0; i < 2; i++) {
    if (clients[i].is_old) {
      return i; // a replaced session still cleaning up
    }
  }
  return 1 - current_slot;
}

typedef enum {
  PROCESS_OK = 0,
  PROCESS_PROMOTE, // probe claimed session; promote before dispatch
  PROCESS_STOP,    // stopped while claiming or oversized request
} process_result_t;

// Process buffered RTSP requests
static process_result_t process_rtsp_buffer(client_slot_t *slot, int sock,
                                            uint8_t *buffer, size_t *buf_len,
                                            size_t buf_capacity) {
  while (*buf_len > 0 && !slot->should_stop) {
    const uint8_t *header_end = rtsp_find_header_end(buffer, *buf_len);
    if (!header_end) {
      break;
    }

    size_t header_len = (size_t)(header_end - buffer) + 4;
    // Invariant: *buf_len < buf_capacity, so buffer[header_len] is in bounds.
    uint8_t saved_hdr = buffer[header_len];
    buffer[header_len] = '\0';
    int content_len = rtsp_parse_content_length((const char *)buffer);
    bool passive = request_is_passive(buffer);
    buffer[header_len] = saved_hdr;

    if (content_len < 0) {
      content_len = 0;
    }

    if ((size_t)content_len >= RTSP_BUFFER_LARGE ||
        header_len >= RTSP_BUFFER_LARGE - (size_t)content_len) {
      ESP_LOGW(TAG, "RTSP request too large (%zu + %d), closing", header_len,
               content_len);
      *buf_len = 0;
      return PROCESS_STOP;
    }

    size_t total_len = header_len + (size_t)content_len;
    if (!passive && !slot->claimed) {
      if (!claim_session(slot)) {
        // Stopped by the server while taking over: drop the request.
        *buf_len = 0;
        return PROCESS_STOP;
      }
      if (slot->is_probe) {
        return PROCESS_PROMOTE;
      }
    }

    if (!slot->claimed && total_len >= buf_capacity) {
      ESP_LOGW(TAG, "Passive request too large (%zu), closing", total_len);
      *buf_len = 0;
      return PROCESS_STOP;
    }

    if (*buf_len < total_len) {
      break;
    }

    // Null-terminate so strcasestr in parse_raw_header won't read past
    // the message boundary (buffer capacity > total_len).
    uint8_t saved = buffer[total_len];
    buffer[total_len] = '\0';
    rtsp_dispatch(sock, slot->conn, buffer, total_len);
    buffer[total_len] = saved;

    if (*buf_len > total_len) {
      memmove(buffer, buffer + total_len, *buf_len - total_len);
    }
    *buf_len -= total_len;
  }
  return PROCESS_OK;
}

// Client task
static void client_task(void *pvParameters) {
  int slot_idx = (int)(intptr_t)pvParameters;
  client_slot_t *slot = &clients[slot_idx];

  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  int sock = slot->socket;
  rtsp_conn_t *conn = slot->conn;
  uint8_t *buffer = slot->handoff_buf;
  size_t buf_len = slot->handoff_len;
  size_t buf_capacity = slot->handoff_cap;
  slot->handoff_buf = NULL;
  slot->handoff_len = 0;
  slot->handoff_cap = 0;
  xSemaphoreGive(s_slot_mutex);

  if (!conn) {
    // Create connection state
    conn = rtsp_conn_create();
    if (!conn) {
      ESP_LOGE(TAG, "Failed to create connection state");
      free(buffer);
      close_slot_socket(slot);
      release_slot(slot);
      vTaskDelete(NULL);
      return;
    }

    // Get client IP address for timing requests
    struct sockaddr_in peer_addr;
    socklen_t peer_len = sizeof(peer_addr);
    if (getpeername(sock, (struct sockaddr *)&peer_addr, &peer_len) == 0) {
      conn->client_ip = peer_addr.sin_addr.s_addr;
      ESP_LOGI(TAG, "Client IP: %u.%u.%u.%u",
               (unsigned int)(conn->client_ip & 0xFF),
               (unsigned int)((conn->client_ip >> 8) & 0xFF),
               (unsigned int)((conn->client_ip >> 16) & 0xFF),
               (unsigned int)((conn->client_ip >> 24) & 0xFF));
    }

    xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
    slot->conn = conn;
    xSemaphoreGive(s_slot_mutex);
  }

  if (!buffer) {
    // Allocate buffer
    buf_capacity = slot->is_probe ? RTSP_BUFFER_PROBE : RTSP_BUFFER_INITIAL;
    buffer = malloc(buf_capacity);
    if (!buffer) {
      ESP_LOGE(TAG, "Failed to allocate buffer");
      xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
      slot->conn = NULL;
      xSemaphoreGive(s_slot_mutex);
      rtsp_conn_free(conn);
      close_slot_socket(slot);
      release_slot(slot);
      vTaskDelete(NULL);
      return;
    }
    buf_len = 0;
  }

  // Socket timeout for stop signal responsiveness
  struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  // Disable Nagle: RTSP control commands (volume, pause) are tiny and must
  // not wait for coalescing/delayed-ACK, which adds tens to hundreds of ms of
  // latency to every command on this connection.
  int nodelay = 1;
  setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

  // Else a phone that goes out of range holds the session for good.  Two
  // minutes, so one that is only asleep keeps it.
  const int keepalive = 1, idle_s = 60, interval_s = 10, probes = 6;
  setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
  setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, &idle_s, sizeof(idle_s));
  setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &interval_s, sizeof(interval_s));
  setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, &probes, sizeof(probes));

  TickType_t connect_tick = xTaskGetTickCount();
  TickType_t last_rx_tick = connect_tick;

  if (buf_len > 0 && server_running && !slot->should_stop) {
    if (process_rtsp_buffer(slot, sock, buffer, &buf_len, buf_capacity) !=
        PROCESS_OK) {
      goto cleanup;
    }
  }

  while (server_running && !slot->should_stop) {
    if (conn->encrypted_mode) {
      // Encrypted mode
      while (server_running && conn->encrypted_mode && !slot->should_stop) {
        if (!ensure_buffer_space(&buffer, &buf_capacity, buf_len, 1024)) {
          goto cleanup;
        }

        int block_len = rtsp_crypto_read_block(sock, conn, buffer + buf_len,
                                               buf_capacity - 1 - buf_len);
        if (block_len <= 0) {
          if (slot->should_stop || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            goto cleanup;
          }
          continue;
        }

        buf_len += (size_t)block_len;
        if (process_rtsp_buffer(slot, sock, buffer, &buf_len, buf_capacity) !=
            PROCESS_OK) {
          goto cleanup;
        }
      }
      goto cleanup;
    }

    // Plain-text mode
    if (slot->claimed) {
      if (!ensure_buffer_space(&buffer, &buf_capacity, buf_len, 512)) {
        break;
      }
    } else if (buf_len >= buf_capacity - 1) {
      ESP_LOGW(TAG, "Unclaimed slot %d exceeded probe buffer, closing",
               slot_idx);
      break;
    }

    ssize_t recv_len =
        recv(sock, buffer + buf_len, buf_capacity - 1 - buf_len, 0);
    if (recv_len <= 0) {
      if (recv_len < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        if (!slot->claimed) {
          TickType_t now = xTaskGetTickCount();
          if ((now - last_rx_tick) >=
                  pdMS_TO_TICKS(UNCLAIMED_IDLE_TIMEOUT_S * 1000) ||
              (now - connect_tick) >=
                  pdMS_TO_TICKS(UNCLAIMED_MAX_LIFETIME_S * 1000)) {
            ESP_LOGI(TAG, "Unclaimed slot %d timed out", slot_idx);
            break;
          }
        }
        continue;
      }
      break;
    }
    last_rx_tick = xTaskGetTickCount();
    buf_len += (size_t)recv_len;
    process_result_t pr =
        process_rtsp_buffer(slot, sock, buffer, &buf_len, buf_capacity);
    if (pr == PROCESS_PROMOTE) {
      if (promote_probe_slot(slot, buffer, buf_len, buf_capacity)) {
        vTaskDelete(NULL);
        return;
      }
      goto cleanup;
    }
    if (pr == PROCESS_STOP) {
      goto cleanup;
    }
    if (!slot->claimed && (xTaskGetTickCount() - connect_tick) >=
                              pdMS_TO_TICKS(UNCLAIMED_MAX_LIFETIME_S * 1000)) {
      ESP_LOGI(TAG, "Unclaimed slot %d reached max lifetime", slot_idx);
      break;
    }
  }

cleanup:
  ESP_LOGI(TAG, "Client slot %d disconnected", slot_idx);
  free(buffer);
  close_slot_socket(slot);

  if (!slot->claimed) {
    // Passive probe (e.g. GET /info on phone wake): never owned a session,
    // so leave audio, NTP, PTP, NVS and the event port alone.
    if (conn->event_socket >= 0) {
      close(conn->event_socket);
      conn->event_socket = -1;
    }
    xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
    slot->conn = NULL;
    xSemaphoreGive(s_slot_mutex);
    rtsp_conn_cleanup(conn);
    rtsp_conn_free(conn);
    release_slot(slot);
    vTaskDelete(NULL);
    return;
  }

  // Immediate: stop audio and NTP
  audio_receiver_stop();
  if (!slot->is_old) {
    // The socket is gone, so the claim on the audio path goes with it. The DACP
    // grace period below only decides when to report a disconnect. A replaced
    // connection releases nothing: is_old is set when the replacement claims
    // the session (its first non-passive request), so before its SETUP, which
    // already owns the claim.
    audio_receiver_end_session();
  }
  audio_output_flush();
  ntp_clock_stop();

  bool has_dacp_remote = conn && conn->protocol_version == 1 &&
                         conn->dacp_id[0] != '\0' &&
                         conn->active_remote[0] != '\0';

  // iOS v1 pause handling needs DACP to distinguish pause from disconnect.
  // Third-party RAOP clients often have no DACP remote; disconnect them
  // immediately instead of delaying slot cleanup with an iOS-only grace path.
  if (has_dacp_remote) {
    if (!slot->should_stop) {
      s_resume_requested = false;
      playback_events_emit(PLAYBACK_SOURCE_AIRPLAY, PLAYBACK_EVENT_PAUSED,
                           NULL);

      // Phase 1: let mDNS settle (3 s), but exit early on resume or reconnect
      for (int i = 0; i < 6 && !slot->should_stop; i++) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (s_resume_requested) {
          ESP_LOGI(TAG,
                   "Resume requested during Phase 1 — skipping to Phase 2");
          break;
        }
      }

      // Phase 2: wait for reconnect as long as DACP service is advertised.
      // Re-probe every ~5 s. The phone unadvertises the service when the
      // user switches away, so disappearance = genuine disconnect.
      if (!slot->should_stop) {
        bool stay = dacp_probe_service() || s_resume_requested;
        if (s_resume_requested) {
          s_resume_requested = false;
          ESP_LOGI(TAG, "Resume requested via button — waiting for reconnect");
          stay = true;
        }
        if (stay) {
          ESP_LOGI(TAG, "DACP still advertised — waiting for reconnect");
        }
        while (stay && !slot->should_stop) {
          // Wait 5 s between probes (10 × 500 ms), checking flags each tick
          for (int i = 0; i < 10 && !slot->should_stop; i++) {
            vTaskDelay(pdMS_TO_TICKS(500));
            if (s_resume_requested) {
              s_resume_requested = false;
              ESP_LOGI(TAG,
                       "Resume requested via button — extending grace period");
            }
          }
          if (slot->should_stop) {
            break;
          }
          // Re-probe: still advertised?
          stay = dacp_probe_service();
          if (stay) {
            ESP_LOGD(TAG, "DACP still advertised — continuing wait");
          } else {
            ESP_LOGI(TAG, "DACP service gone — genuine disconnect");
          }
        }
      }

      if (slot->is_old) {
        // New client connected during grace period — treat as reconnect
        ESP_LOGI(TAG, "Client reconnected during grace period");
      } else {
        ESP_LOGI(TAG, "Grace period expired — full disconnect");
        dacp_clear_session();
        playback_events_emit(PLAYBACK_SOURCE_AIRPLAY,
                             PLAYBACK_EVENT_DISCONNECTED, NULL);
      }
    } else {
      // Forcefully stopped (server shutdown or replaced by new client)
      dacp_clear_session();
      playback_events_emit(PLAYBACK_SOURCE_AIRPLAY, PLAYBACK_EVENT_DISCONNECTED,
                           NULL);
    }
  } else {
    // v2 / unknown — no grace period, clear immediately.
    dacp_clear_session();
    playback_events_emit(PLAYBACK_SOURCE_AIRPLAY, PLAYBACK_EVENT_DISCONNECTED,
                         NULL);
  }

  // When being replaced by a new client (is_old), skip global state changes —
  // the new session's SETUP already manages PTP and the event port task.
  if (!slot->is_old) {
    ptp_clock_init(); // Restart PTP (stopped during v1 SETUP to free sockets)
    rtsp_stop_event_port_task();
  } else if (rtsp_event_port_listen_socket() >= 0 &&
             rtsp_event_port_listen_socket() == conn->event_socket) {
    // Old task still using our socket — stop it before closing
    rtsp_stop_event_port_task();
  }

  if (conn->event_socket >= 0) {
    close(conn->event_socket);
    conn->event_socket = -1;
  }

  // Clear PTP clock for fresh sync on next connection and persist volume.
  // Done here, not in rtsp_conn_cleanup()/rtsp_conn_free(), so a passive probe
  // closing cannot wipe the clock or write flash during active playback.
  ptp_clock_clear();
  settings_persist_volume();

  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  slot->conn = NULL;
  xSemaphoreGive(s_slot_mutex);

  rtsp_conn_cleanup(conn);
  rtsp_conn_free(conn);
  release_slot(slot);

  vTaskDelete(NULL);
}

// Signal old client to stop (non-blocking; caller holds s_slot_mutex)
static void signal_old_client_stop(int old_slot) {
  client_slot_t *old = &clients[old_slot];
  if (old->task == NULL) {
    return;
  }

  ESP_LOGI(TAG, "Signaling old client in slot %d to stop", old_slot);
  old->is_old = true;
  old->should_stop = true;

  // Shutdown socket to unblock recv
  if (old->socket >= 0) {
    shutdown(old->socket, SHUT_RDWR);
  }
  // Task will clean itself up
}

// Not signal_old_client_stop(): nothing replaces these clients, so any claimed
// session has to release the audio path itself. Stop all slots so a lingering
// probe in the other slot cannot block an update.
static bool end_current_session(void) {
  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  for (int i = 0; i < 2; i++) {
    if (clients[i].task != NULL) {
      clients[i].should_stop = true;
      if (clients[i].socket >= 0) {
        shutdown(clients[i].socket, SHUT_RDWR);
      }
    }
  }
  xSemaphoreGive(s_slot_mutex);
  for (int i = 0; i < SLOT_EXIT_TIMEOUT && rtsp_server_busy(); i++) {
    vTaskDelay(pdMS_TO_TICKS(SLOT_EXIT_POLL_MS));
  }
  return !rtsp_server_busy();
}

static void server_task(void *pvParameters) {
  (void)pvParameters;

  struct sockaddr_in server_addr, client_addr;
  socklen_t client_addr_len = sizeof(client_addr);

  if (s_slot_mutex == NULL) {
    s_slot_mutex = xSemaphoreCreateMutex();
    if (s_slot_mutex == NULL) {
      ESP_LOGE(TAG, "Failed to create slot mutex");
      server_task_handle = NULL;
      vTaskDelete(NULL);
      return;
    }
  }

  // Initialize slots
  s_promoting = false;
  for (int i = 0; i < 2; i++) {
    clients[i].socket = -1;
    clients[i].conn = NULL;
    clients[i].task = NULL;
    clients[i].should_stop = false;
    clients[i].is_old = false;
    clients[i].claimed = false;
    clients[i].is_probe = false;
    clients[i].handoff_buf = NULL;
    clients[i].handoff_len = 0;
    clients[i].handoff_cap = 0;
  }

  server_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (server_socket < 0) {
    ESP_LOGE(TAG, "Failed to create socket: %d", errno);
    server_task_handle = NULL;
    vTaskDelete(NULL);
    return;
  }

  int opt = 1;
  setsockopt(server_socket, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  memset(&server_addr, 0, sizeof(server_addr));
  server_addr.sin_family = AF_INET;
  server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
  server_addr.sin_port = htons(airplay_rtsp_port());

  if (bind(server_socket, (struct sockaddr *)&server_addr,
           sizeof(server_addr)) < 0) {
    ESP_LOGE(TAG, "Failed to bind: %d", errno);
    close(server_socket);
    server_socket = -1;
    server_task_handle = NULL;
    vTaskDelete(NULL);
    return;
  }

  if (listen(server_socket, 5) < 0) {
    ESP_LOGE(TAG, "Failed to listen: %d", errno);
    close(server_socket);
    server_socket = -1;
    server_task_handle = NULL;
    vTaskDelete(NULL);
    return;
  }

  ESP_LOGI(TAG, "RTSP server listening on port %d", airplay_rtsp_port());
  server_running = true;

  update_c3_open();
  while (server_running) {
    if (update_c3_wait(server_socket, end_current_session)) {
      continue;
    }
    int new_socket = accept(server_socket, (struct sockaddr *)&client_addr,
                            &client_addr_len);
    if (new_socket < 0) {
      if (server_running) {
        ESP_LOGE(TAG, "Failed to accept: %d", errno);
      }
      continue;
    }

    ESP_LOGI(TAG, "New client connected");

    // The previous session is not stopped here. It is stopped in
    // claim_session() once the new connection sends a non-passive request, so
    // a probe like GET /info cannot kill active playback.
    int new_slot = -1;
    for (int attempt = 0; attempt < 2 && server_running; attempt++) {
      int promote_wait = SLOT_EXIT_TIMEOUT;
      while (s_promoting && server_running && promote_wait-- > 0) {
        vTaskDelay(pdMS_TO_TICKS(SLOT_EXIT_POLL_MS));
      }

      xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
      if (s_promoting || !server_running) {
        xSemaphoreGive(s_slot_mutex);
        break;
      }
      int candidate = pick_slot_for_new_client();
      bool busy = clients[candidate].task != NULL;
      if (busy) {
        // Its should_stop also stops it from claiming the session meanwhile.
        clients[candidate].should_stop = true;
        if (clients[candidate].socket >= 0) {
          shutdown(clients[candidate].socket, SHUT_RDWR);
        }
        xSemaphoreGive(s_slot_mutex);

        int timeout = SLOT_EXIT_TIMEOUT;
        while (clients[candidate].task != NULL && timeout > 0) {
          vTaskDelay(pdMS_TO_TICKS(SLOT_EXIT_POLL_MS));
          timeout--;
        }
        if (clients[candidate].task != NULL) {
          ESP_LOGE(TAG, "Slot %d task did not exit in time", candidate);
          break;
        }
        xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
        if (s_promoting || clients[candidate].task != NULL || !server_running) {
          xSemaphoreGive(s_slot_mutex);
          continue; // promotion raced during wait; re-pick slot
        }
      }

      new_slot = candidate;
      clients[new_slot].socket = new_socket;
      clients[new_slot].conn = NULL;
      clients[new_slot].should_stop = false;
      clients[new_slot].is_old = false;
      clients[new_slot].claimed = false;
      clients[new_slot].is_probe = (PROBE_STACK_SIZE < CLIENT_STACK_SIZE);
      clients[new_slot].handoff_buf = NULL;
      clients[new_slot].handoff_len = 0;
      clients[new_slot].handoff_cap = 0;

      // Start new client task immediately. It blocks on the mutex if it tries
      // to claim before this section ends.
      clients[new_slot].task = NULL;
      BaseType_t task_ret =
          xTaskCreate(client_task,
                      clients[new_slot].is_probe ? "rtsp_probe" : "rtsp_client",
                      PROBE_STACK_SIZE, (void *)(intptr_t)new_slot, 5,
                      &clients[new_slot].task);
      if (task_ret != pdPASS) {
        ESP_LOGW(TAG, "Failed to create client task, refusing connection");
        clients[new_slot].socket = -1;
        clients[new_slot].is_probe = false;
        clients[new_slot].task = NULL;
        new_slot = -1;
      }
      xSemaphoreGive(s_slot_mutex);
      break;
    }

    if (new_slot < 0) {
      close(new_socket);
    }
  }

  // Stop all clients
  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  for (int i = 0; i < 2; i++) {
    if (clients[i].task != NULL) {
      clients[i].should_stop = true;
      if (clients[i].socket >= 0) {
        shutdown(clients[i].socket, SHUT_RDWR);
      }
    }
  }
  xSemaphoreGive(s_slot_mutex);

  for (int i = 0; i < 25 && rtsp_server_busy(); i++) {
    vTaskDelay(pdMS_TO_TICKS(SLOT_EXIT_POLL_MS));
  }

  if (server_socket >= 0) {
    close(server_socket);
    server_socket = -1;
  }

  server_task_handle = NULL;
  vTaskDelete(NULL);
}

static bool rtsp_server_wait_for_task_stopped(int timeout_ticks) {
  while (server_task_handle != NULL && timeout_ticks-- > 0) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  return server_task_handle == NULL;
}

esp_err_t rtsp_server_start(void) {
  if (server_task_handle != NULL) {
    if (server_running) {
      return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGW(TAG, "RTSP server task still stopping, waiting");
    if (!rtsp_server_wait_for_task_stopped(40)) {
      ESP_LOGE(TAG, "Previous RTSP server task did not stop");
      return ESP_ERR_INVALID_STATE;
    }
  }

#ifdef CONFIG_AIRPLAY_CLASSIC
  // Parsing the key and deriving the first blinding pair costs the best part
  // of a second; a sender waiting on its OPTIONS response gives up before
  // that. Do it before the listener exists so it cannot land mid-request.
  rsa_init();
#endif

  BaseType_t task_ret =
      xTaskCreate(server_task, "rtsp_server", SERVER_STACK_SIZE, NULL, 5,
                  &server_task_handle);
  if (task_ret != pdPASS || server_task_handle == NULL) {
    return ESP_FAIL;
  }

  return ESP_OK;
}

void rtsp_server_stop(void) {
  server_running = false;

  if (server_socket >= 0) {
    shutdown(server_socket, SHUT_RDWR);
    close(server_socket);
    server_socket = -1;
  }

  if (server_task_handle != NULL) {
    if (!rtsp_server_wait_for_task_stopped(40)) {
      ESP_LOGW(TAG, "RTSP server task did not exit within timeout");
    }
  }
}
