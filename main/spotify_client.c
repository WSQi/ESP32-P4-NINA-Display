/**
 * @file spotify_client.c
 * @brief Spotify Web API client — playback state, controls, and album art fetching.
 *
 * All HTTP calls use esp_http_client with esp_crt_bundle for TLS verification.
 * Response buffers are allocated from SPIRAM. Cached playback state is
 * mutex-protected for safe access from multiple FreeRTOS tasks.
 */

#include "spotify_client.h"
#include "spotify_auth.h"
#include "http_fetch.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "net_trace.h"

static const char *TAG = "spotify_client";

/* Response buffer for currently-playing endpoint (JSON can be large) */
#define SPOTIFY_RESPONSE_BUF_SIZE   16384

/* Response buffer cap for album art JPEG downloads */
#define SPOTIFY_ART_MAX_SIZE        (512 * 1024)   /* 512 KB max */

/* Cap on manual Location-following hops for album art (streaming path) */
#define SPOTIFY_ART_MAX_REDIRECTS   3

/* HTTP timeout for Spotify API requests */
#define SPOTIFY_HTTP_TIMEOUT_MS     10000

/* Spotify API base URL */
#define SPOTIFY_API_BASE            "https://api.spotify.com/v1/me/player"

// =============================================================================
// Internal State
// =============================================================================

static SemaphoreHandle_t s_mutex;
static spotify_playback_t s_cached_playback;

QueueHandle_t spotify_action_queue;

/* Player keep-alive slot + auth scratch, defined further down; the control
 * path shares this one TLS session instead of opening a second one. */
static SemaphoreHandle_t s_player_mutex;
static http_fetch_conn_t *s_player_conn;
static char *s_player_token_buf;
#define AUTH_HEADER_BUF_SIZE 1100
#define SPOTIFY_TOKEN_BUF_SIZE AUTH_HEADER_BUF_SIZE
static void player_conn_destroy(void);

// =============================================================================
// Helpers
// =============================================================================

/* Target Spotify Connect device id ("" = whatever is currently active).
 * Persisted to the shared "spotify" NVS namespace under "target_dev".
 * Written by the httpd task and read by the poll task, so the string is
 * guarded by a spinlock (NVS I/O happens outside the critical section). */
static char s_target_device[64];
static portMUX_TYPE s_target_mux = portMUX_INITIALIZER_UNLOCKED;

/* Staged transfer target for SPOTIFY_ACTION_TRANSFER (see header). A valid
 * staged entry may be an empty string: clear the target without a transfer. */
static char s_staged_device[SPOTIFY_MAX_DEVICE_ID_LEN];
static bool s_staged_valid;
static portMUX_TYPE s_staged_mux = portMUX_INITIALIZER_UNLOCKED;

/* Staged volume for SPOTIFY_ACTION_VOLUME (-1 = nothing staged). */
static int s_staged_volume = -1;
static portMUX_TYPE s_staged_volume_mux = portMUX_INITIALIZER_UNLOCKED;

/* Cached Connect-device list + revision, guarded by s_mutex. */
static spotify_device_info_t s_devices[SPOTIFY_MAX_DEVICES];
static int s_device_count;
static uint32_t s_devices_revision;

static void load_target_device(void)
{
    char tmp[sizeof(s_target_device)];
    tmp[0] = '\0';
    nvs_handle_t h;
    if (nvs_open("spotify", NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(tmp);
        if (nvs_get_str(h, "target_dev", tmp, &len) != ESP_OK) {
            tmp[0] = '\0';
        }
        nvs_close(h);
    }
    portENTER_CRITICAL(&s_target_mux);
    memcpy(s_target_device, tmp, sizeof(s_target_device));
    portEXIT_CRITICAL(&s_target_mux);
}

esp_err_t spotify_client_set_target_device(const char *device_id)
{
    portENTER_CRITICAL(&s_target_mux);
    snprintf(s_target_device, sizeof(s_target_device), "%s", device_id ? device_id : "");
    portEXIT_CRITICAL(&s_target_mux);

    char tmp[sizeof(s_target_device)];
    spotify_client_get_target_device(tmp, sizeof(tmp));
    nvs_handle_t h;
    if (nvs_open("spotify", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "target_dev", tmp);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Spotify control target: %s", tmp[0] ? tmp : "(active device)");
    return ESP_OK;
}

void spotify_client_get_target_device(char *buf, size_t buf_size)
{
    if (!buf || buf_size == 0) return;
    portENTER_CRITICAL(&s_target_mux);
    snprintf(buf, buf_size, "%s", s_target_device);
    portEXIT_CRITICAL(&s_target_mux);
}

void spotify_client_stage_transfer(const char *device_id)
{
    /* Reflect the choice immediately in RAM so the UI pill does not flip back
     * to the old device on the next poll tick; the poll task persists it after
     * the transfer succeeds. */
    portENTER_CRITICAL(&s_target_mux);
    snprintf(s_target_device, sizeof(s_target_device), "%s", device_id ? device_id : "");
    portEXIT_CRITICAL(&s_target_mux);

    portENTER_CRITICAL(&s_staged_mux);
    snprintf(s_staged_device, sizeof(s_staged_device), "%s", device_id ? device_id : "");
    s_staged_valid = true;
    portEXIT_CRITICAL(&s_staged_mux);
}

bool spotify_client_take_staged_transfer(char *buf, size_t buf_size)
{
    if (!buf || buf_size == 0) return false;
    bool valid = false;
    portENTER_CRITICAL(&s_staged_mux);
    if (s_staged_valid) {
        snprintf(buf, buf_size, "%s", s_staged_device);
        s_staged_valid = false;
        valid = true;
    }
    portEXIT_CRITICAL(&s_staged_mux);
    return valid;
}

void spotify_client_stage_volume(int volume_percent)
{
    if (volume_percent < 0) volume_percent = 0;
    if (volume_percent > 100) volume_percent = 100;
    portENTER_CRITICAL(&s_staged_volume_mux);
    s_staged_volume = volume_percent;
    portEXIT_CRITICAL(&s_staged_volume_mux);
}

bool spotify_client_take_staged_volume(int *volume_out)
{
    bool valid = false;
    portENTER_CRITICAL(&s_staged_volume_mux);
    if (s_staged_volume >= 0) {
        if (volume_out) *volume_out = s_staged_volume;
        s_staged_volume = -1;
        valid = true;
    }
    portEXIT_CRITICAL(&s_staged_volume_mux);
    return valid;
}

int spotify_client_get_devices(spotify_device_info_t *out, int max_count)
{
    if (!out || max_count <= 0) return 0;
    int n = 0;
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        n = s_device_count < max_count ? s_device_count : max_count;
        memcpy(out, s_devices, sizeof(*out) * (size_t)n);
        xSemaphoreGive(s_mutex);
    }
    return n;
}

uint32_t spotify_client_devices_revision(void)
{
    uint32_t rev = 0;
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        rev = s_devices_revision;
        xSemaphoreGive(s_mutex);
    }
    return rev;
}

/**
 * Send a playback control request over the SAME keep-alive slot the poll uses.
 * Sharing one TLS session is deliberate: internal DMA-capable RAM cannot hold a
 * second concurrent TLS context alongside the SDIO WiFi buffers, and a control
 * press must not force a fresh handshake.
 *
 * @param path   API path after /me/player, e.g. "/play" or "" for the player
 * @param method esp_http_client_method_t (HTTP_METHOD_PUT / HTTP_METHOD_POST)
 * @param json   optional small JSON body; NULL = empty body
 * @param use_target  true = append ?device_id=<target> when a target is set
 * @return ESP_OK on 2xx response, ESP_FAIL otherwise
 */
static esp_err_t send_control_request(const char *path, int method,
                                      const char *json, bool use_target)
{
    if (!s_player_mutex) return ESP_FAIL;
    if (xSemaphoreTake(s_player_mutex, portMAX_DELAY) != pdTRUE) return ESP_FAIL;

    esp_err_t ret = ESP_FAIL;

    if (!s_player_conn) {
        s_player_conn = http_fetch_conn_create();
        if (!s_player_conn) {
            ESP_LOGE(TAG, "Failed to create control connection slot");
            goto unlock;
        }
    }
    if (!s_player_token_buf) {
        s_player_token_buf = heap_caps_malloc(SPOTIFY_TOKEN_BUF_SIZE, MALLOC_CAP_SPIRAM);
        if (!s_player_token_buf) {
            ESP_LOGE(TAG, "Failed to allocate control token buffer");
            goto unlock;
        }
    }
    if (spotify_auth_get_access_token(s_player_token_buf, SPOTIFY_TOKEN_BUF_SIZE) != ESP_OK) {
        goto unlock;
    }

    char url[384];
    int n;
    char target[sizeof(s_target_device)];
    spotify_client_get_target_device(target, sizeof(target));
    if (use_target && target[0]) {
        /* Paths with a query (e.g. /volume?volume_percent=50) need '&'. */
        const char *sep = (path && strchr(path, '?')) ? "&" : "?";
        n = snprintf(url, sizeof(url), "%s%s%sdevice_id=%s",
                     SPOTIFY_API_BASE, path ? path : "", sep, target);
    } else {
        n = snprintf(url, sizeof(url), "%s%s", SPOTIFY_API_BASE, path ? path : "");
    }
    if (n <= 0 || n >= (int)sizeof(url)) {
        ESP_LOGW(TAG, "Control URL truncated");
        goto unlock;
    }

    int status = 0;
    http_fetch_opts_t opts = {
        .use_tls_bundle = true,
        .timeout_ms = SPOTIFY_HTTP_TIMEOUT_MS,
        .max_attempts = 1,
        .max_response_bytes = 1024,
        .bearer_token = s_player_token_buf,
        .conn = s_player_conn,
        .status_out = &status,
        .method = method,
        .post_body = json,
        .content_type = "application/json",
    };

    char *body = NULL;
    size_t body_len = 0;
    net_ev_note(pcTaskGetName(NULL));
    esp_err_t err = http_fetch_text(url, &opts, &body, &body_len);
    if (body) heap_caps_free(body);

    if (err == ESP_OK && status >= 200 && status < 300) {
        ESP_LOGD(TAG, "Control request OK: %s → %d", url, status);
        ret = ESP_OK;
    } else if (status == 401) {
        ESP_LOGW(TAG, "HTTP 401 for %s — invalidating token", url);
        spotify_auth_invalidate_token();
        player_conn_destroy();
    } else if (status == 404 && (use_target || !path || !path[0]) && target[0]) {
        /* The chosen device disappeared; fall back to the active device so the
         * next press still works instead of failing forever. */
        ESP_LOGW(TAG, "Target device %s not found — clearing target", target);
        spotify_client_set_target_device("");
    } else {
        ESP_LOGW(TAG, "Control request failed: %s → HTTP %d (%s)", url, status,
                 esp_err_to_name(err));
        if (err != ESP_OK) player_conn_destroy();
    }

unlock:
    xSemaphoreGive(s_player_mutex);
    return ret;
}

// =============================================================================
// Public API — Init
// =============================================================================

/* Guards s_player_conn and s_player_shutdown. Held for the full lifetime of
 * any player/album-art HTTP request so spotify_client_prepare_shutdown can
 * guarantee no request is in flight before it destroys the handle. */
static bool s_player_shutdown = false;

void spotify_client_init(void)
{
    /* Idempotent: called early (before the dashboard is built, so pages that
     * read cached Spotify state during creation see a valid mutex) and again
     * from the boot paths as a guard against future reordering. */
    static bool initialized = false;
    if (initialized) return;
    initialized = true;

    s_mutex = xSemaphoreCreateMutex();
    s_player_mutex = xSemaphoreCreateMutex();
    memset(&s_cached_playback, 0, sizeof(s_cached_playback));
    spotify_action_queue = xQueueCreate(4, sizeof(spotify_action_t));
    load_target_device();
    ESP_LOGI(TAG, "Spotify client initialized");
}

// =============================================================================
// Public API — Get Currently Playing (persistent keep-alive connection)
// =============================================================================

/* Persistent keep-alive slot for the currently-playing endpoint. http_fetch's
 * conn owns the underlying esp_http_client handle and its own stale/dead
 * keep-alive reconnect-once logic (mirrors the hand-rolled retry this used
 * to do here directly). Shared by the poll GET and the playback controls. */
/* s_player_conn is declared near the top (control path shares it). */

/* PSRAM buffer for the raw access token passed to http_fetch's bearer_token
 * option (http_fetch prepends "Bearer " itself, so no prefix room needed
 * here, unlike s_auth_header_buf above). Lazy-allocated on first use. */
/* s_player_token_buf / SPOTIFY_TOKEN_BUF_SIZE declared near the top. */

/* Caller must hold s_player_mutex. */
static void player_conn_destroy(void)
{
    if (s_player_conn) {
        http_fetch_conn_destroy(s_player_conn);
        s_player_conn = NULL;
    }
}

esp_err_t spotify_client_get_currently_playing(spotify_playback_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    if (!s_player_mutex) return ESP_FAIL;

    /* Hold the player mutex for the whole request so prepare_shutdown cannot
     * destroy the handle mid-flight. This poll is the resumption point after a
     * shutdown, so clear the flag before (re)creating the handle. */
    if (xSemaphoreTake(s_player_mutex, portMAX_DELAY) != pdTRUE) {
        return ESP_FAIL;
    }
    s_player_shutdown = false;

    esp_err_t ret = ESP_FAIL;

    if (!s_player_conn) {
        s_player_conn = http_fetch_conn_create();
        if (!s_player_conn) {
            ESP_LOGE(TAG, "Failed to create http_fetch conn for currently-playing");
            ret = ESP_FAIL;
            goto unlock;
        }
    }

    if (!s_player_token_buf) {
        s_player_token_buf = heap_caps_malloc(SPOTIFY_TOKEN_BUF_SIZE, MALLOC_CAP_SPIRAM);
        if (!s_player_token_buf) {
            ESP_LOGE(TAG, "Failed to allocate token buffer from PSRAM");
            ret = ESP_FAIL;
            goto unlock;
        }
    }
    if (spotify_auth_get_access_token(s_player_token_buf, SPOTIFY_TOKEN_BUF_SIZE) != ESP_OK) {
        ESP_LOGW(TAG, "No valid access token available");
        ret = ESP_FAIL;
        goto unlock;
    }

    int status = 0;
    char *body = NULL;
    size_t body_len = 0;
    http_fetch_opts_t opts = {
        .use_tls_bundle = true,
        .timeout_ms = SPOTIFY_HTTP_TIMEOUT_MS,
        .max_attempts = 1,        /* conn's internal stale-reconnect covers the
                                    * hand-rolled retry this call used to do */
        .max_response_bytes = SPOTIFY_RESPONSE_BUF_SIZE,
        .bearer_token = s_player_token_buf,
        .conn = s_player_conn,
        .status_out = &status,
    };

    esp_err_t err = http_fetch_text(SPOTIFY_API_BASE "/currently-playing", &opts,
                                     &body, &body_len);

    /* 204 = nothing currently playing. Any 2xx (including 204) is success to
     * http_fetch, so this arrives as err == ESP_OK with an empty body; keep
     * the connection alive, same as before. */
    if (status == 204) {
        ESP_LOGD(TAG, "No active playback (204)");
        if (body) heap_caps_free(body);

        /* Update cached state to reflect nothing playing */
        if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            s_cached_playback.is_playing = false;
            s_cached_playback.is_active = false;
            xSemaphoreGive(s_mutex);
        }

        memset(out, 0, sizeof(*out));
        ret = ESP_ERR_NOT_FOUND;
        goto unlock;
    }

    if (status == 401) {
        ESP_LOGW(TAG, "HTTP 401 from currently-playing — invalidating token");
        spotify_auth_invalidate_token();
        if (body) heap_caps_free(body);
        player_conn_destroy();
        ret = ESP_FAIL;
        goto unlock;
    }

    if (err != ESP_OK || status != 200) {
        ESP_LOGW(TAG, "currently-playing failed: %s (HTTP %d)",
                 esp_err_to_name(err), status);
        if (body) heap_caps_free(body);
        player_conn_destroy();
        ret = ESP_FAIL;
        goto unlock;
    }

    if (body_len == 0) {
        ESP_LOGW(TAG, "Empty response body from currently-playing");
        if (body) heap_caps_free(body);
        ret = ESP_FAIL;
        goto unlock;
    }

    /* Parse JSON */
    cJSON *json = cJSON_Parse(body);
    heap_caps_free(body);

    if (!json) {
        /* Likely a truncated/partial body on a reused connection — destroy so
         * the next poll starts on a clean connection. */
        ESP_LOGW(TAG, "Failed to parse currently-playing JSON");
        player_conn_destroy();
        ret = ESP_FAIL;
        goto unlock;
    }

    /* Extract fields */
    spotify_playback_t pb;
    memset(&pb, 0, sizeof(pb));

    cJSON *is_playing = cJSON_GetObjectItem(json, "is_playing");
    pb.is_playing = cJSON_IsTrue(is_playing);
    pb.is_active = true;

    cJSON *progress = cJSON_GetObjectItem(json, "progress_ms");
    if (cJSON_IsNumber(progress)) {
        pb.progress_ms = (int)progress->valuedouble;
    }

    cJSON *item = cJSON_GetObjectItem(json, "item");
    if (item && cJSON_IsObject(item)) {
        /* Track title */
        cJSON *name = cJSON_GetObjectItem(item, "name");
        if (cJSON_IsString(name) && name->valuestring) {
            snprintf(pb.track_title, sizeof(pb.track_title), "%s", name->valuestring);
        }

        /* Track ID */
        cJSON *id = cJSON_GetObjectItem(item, "id");
        if (cJSON_IsString(id) && id->valuestring) {
            snprintf(pb.track_id, sizeof(pb.track_id), "%s", id->valuestring);
        }

        /* Duration */
        cJSON *duration = cJSON_GetObjectItem(item, "duration_ms");
        if (cJSON_IsNumber(duration)) {
            pb.duration_ms = (int)duration->valuedouble;
        }

        /* First artist name */
        cJSON *artists = cJSON_GetObjectItem(item, "artists");
        if (cJSON_IsArray(artists) && cJSON_GetArraySize(artists) > 0) {
            cJSON *first_artist = cJSON_GetArrayItem(artists, 0);
            cJSON *artist_name = cJSON_GetObjectItem(first_artist, "name");
            if (cJSON_IsString(artist_name) && artist_name->valuestring) {
                snprintf(pb.artist_name, sizeof(pb.artist_name), "%s", artist_name->valuestring);
            }
        }

        /* Album name and art URL */
        cJSON *album = cJSON_GetObjectItem(item, "album");
        if (album && cJSON_IsObject(album)) {
            cJSON *album_name = cJSON_GetObjectItem(album, "name");
            if (cJSON_IsString(album_name) && album_name->valuestring) {
                snprintf(pb.album_name, sizeof(pb.album_name), "%s", album_name->valuestring);
            }

            /* First image (largest, typically 640x640) */
            cJSON *images = cJSON_GetObjectItem(album, "images");
            if (cJSON_IsArray(images) && cJSON_GetArraySize(images) > 0) {
                cJSON *first_image = cJSON_GetArrayItem(images, 0);
                cJSON *img_url = cJSON_GetObjectItem(first_image, "url");
                if (cJSON_IsString(img_url) && img_url->valuestring) {
                    snprintf(pb.album_art_url, sizeof(pb.album_art_url), "%s", img_url->valuestring);
                }
            }
        }
    }

    /* Active Connect device — shown in the on-device device selector. */
    cJSON *device = cJSON_GetObjectItem(json, "device");
    if (device && cJSON_IsObject(device)) {
        cJSON *did = cJSON_GetObjectItem(device, "id");
        if (cJSON_IsString(did) && did->valuestring) {
            snprintf(pb.device_id, sizeof(pb.device_id), "%s", did->valuestring);
        }
        cJSON *dname = cJSON_GetObjectItem(device, "name");
        if (cJSON_IsString(dname) && dname->valuestring) {
            snprintf(pb.device_name, sizeof(pb.device_name), "%s", dname->valuestring);
        }
        cJSON *vol = cJSON_GetObjectItem(device, "volume_percent");
        if (cJSON_IsNumber(vol)) {
            int v = (int)vol->valuedouble;
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            pb.volume_percent = v;
            pb.has_volume = true;
        }
    }

    cJSON_Delete(json);

    pb.fetched_at_ms = esp_timer_get_time() / 1000;

    /* Update cached state under mutex */
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        memcpy(&s_cached_playback, &pb, sizeof(pb));
        xSemaphoreGive(s_mutex);
    }

    memcpy(out, &pb, sizeof(pb));

    ESP_LOGD(TAG, "Now playing: \"%s\" by %s (%s)", pb.track_title, pb.artist_name,
             pb.is_playing ? "playing" : "paused");

    ret = ESP_OK;

unlock:
    xSemaphoreGive(s_player_mutex);
    return ret;
}

// =============================================================================
// Public API — Cached Playback State
// =============================================================================

void spotify_client_get_cached_playback(spotify_playback_t *out)
{
    if (!out) return;

    /* The web server starts before spotify_client_init(); callers reached from
     * HTTP handlers or the first dashboard build must not touch a NULL mutex. */
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        memcpy(out, &s_cached_playback, sizeof(s_cached_playback));
        xSemaphoreGive(s_mutex);
    } else {
        memset(out, 0, sizeof(*out));
    }
}

void spotify_client_clear_devices(void)
{
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        memset(s_devices, 0, sizeof(s_devices));
        s_device_count = 0;
        s_devices_revision++;
        xSemaphoreGive(s_mutex);
    } else {
        memset(s_devices, 0, sizeof(s_devices));
        s_device_count = 0;
        s_devices_revision++;
    }
}

void spotify_client_clear_cached_playback(void)
{
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        memset(&s_cached_playback, 0, sizeof(s_cached_playback));
        xSemaphoreGive(s_mutex);
    } else {
        memset(&s_cached_playback, 0, sizeof(s_cached_playback));
    }
}

bool spotify_client_is_playing_cached(void)
{
    bool playing = false;
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        playing = s_cached_playback.is_playing && s_cached_playback.is_active;
        xSemaphoreGive(s_mutex);
    }
    return playing;
}

// =============================================================================
// Public API — Playback Controls
// =============================================================================

esp_err_t spotify_client_play(void)
{
    return send_control_request("/play", HTTP_METHOD_PUT, NULL, true);
}

esp_err_t spotify_client_pause(void)
{
    return send_control_request("/pause", HTTP_METHOD_PUT, NULL, true);
}

esp_err_t spotify_client_next(void)
{
    return send_control_request("/next", HTTP_METHOD_POST, NULL, true);
}

esp_err_t spotify_client_previous(void)
{
    return send_control_request("/previous", HTTP_METHOD_POST, NULL, true);
}

esp_err_t spotify_client_set_volume(int volume_percent)
{
    if (volume_percent < 0) volume_percent = 0;
    if (volume_percent > 100) volume_percent = 100;
    char path[48];
    snprintf(path, sizeof(path), "/volume?volume_percent=%d", volume_percent);
    return send_control_request(path, HTTP_METHOD_PUT, NULL, true);
}

esp_err_t spotify_client_transfer(const char *device_id)
{
    if (!device_id || !device_id[0]) return ESP_ERR_INVALID_ARG;
    char body[160];
    snprintf(body, sizeof(body), "{\"device_ids\":[\"%s\"],\"play\":true}", device_id);
    esp_err_t err = send_control_request("", HTTP_METHOD_PUT, body, false);
    if (err == ESP_OK) spotify_client_set_target_device(device_id);
    return err;
}

esp_err_t spotify_client_get_devices_json(char **out_json, size_t *out_len)
{
    if (!out_json || !out_len) return ESP_ERR_INVALID_ARG;
    *out_json = NULL;
    *out_len = 0;
    if (!s_player_mutex) return ESP_FAIL;

    /* Share the player keep-alive slot for the same reason controls do: one
     * TLS session at a time, so a config-page listing cannot race the poll
     * task's connection or exhaust internal DMA. */
    if (xSemaphoreTake(s_player_mutex, portMAX_DELAY) != pdTRUE) return ESP_FAIL;

    esp_err_t ret = ESP_FAIL;

    if (!s_player_conn) {
        s_player_conn = http_fetch_conn_create();
        if (!s_player_conn) {
            ESP_LOGE(TAG, "Failed to create connection slot for devices");
            goto unlock;
        }
    }
    if (!s_player_token_buf) {
        s_player_token_buf = heap_caps_malloc(SPOTIFY_TOKEN_BUF_SIZE, MALLOC_CAP_SPIRAM);
        if (!s_player_token_buf) {
            ESP_LOGE(TAG, "Failed to allocate token buffer for devices");
            goto unlock;
        }
    }
    if (spotify_auth_get_access_token(s_player_token_buf, SPOTIFY_TOKEN_BUF_SIZE) != ESP_OK) {
        goto unlock;
    }

    int status = 0;
    http_fetch_opts_t opts = {
        .use_tls_bundle = true,
        .timeout_ms = SPOTIFY_HTTP_TIMEOUT_MS,
        .max_attempts = 1,
        .max_response_bytes = 8192,
        .bearer_token = s_player_token_buf,
        .conn = s_player_conn,
        .status_out = &status,
    };
    char *body = NULL;
    size_t len = 0;
    esp_err_t err = http_fetch_text(SPOTIFY_API_BASE "/devices", &opts, &body, &len);

    if (err != ESP_OK || status != 200 || !body) {
        if (body) heap_caps_free(body);
        if (status == 401) {
            spotify_auth_invalidate_token();
            player_conn_destroy();
        } else if (err != ESP_OK) {
            player_conn_destroy();
        }
        goto unlock;
    }
    *out_json = body;
    *out_len = len;
    ret = ESP_OK;

unlock:
    xSemaphoreGive(s_player_mutex);
    return ret;
}

esp_err_t spotify_client_refresh_devices(void)
{
    char *json = NULL;
    size_t len = 0;
    esp_err_t err = spotify_client_get_devices_json(&json, &len);
    if (err != ESP_OK || !json) return ESP_FAIL;

    cJSON *root = cJSON_Parse(json);
    heap_caps_free(json);
    if (!root) {
        ESP_LOGW(TAG, "Failed to parse devices JSON");
        return ESP_FAIL;
    }

    spotify_device_info_t tmp[SPOTIFY_MAX_DEVICES];
    memset(tmp, 0, sizeof(tmp));
    int n = 0;

    cJSON *arr = cJSON_GetObjectItem(root, "devices");
    if (cJSON_IsArray(arr)) {
        int total = cJSON_GetArraySize(arr);
        for (int i = 0; i < total && n < SPOTIFY_MAX_DEVICES; i++) {
            cJSON *d = cJSON_GetArrayItem(arr, i);
            if (!d || !cJSON_IsObject(d)) continue;
            cJSON *id = cJSON_GetObjectItem(d, "id");
            if (!cJSON_IsString(id) || !id->valuestring || !id->valuestring[0]) continue;
            cJSON *name = cJSON_GetObjectItem(d, "name");
            cJSON *active = cJSON_GetObjectItem(d, "is_active");
            snprintf(tmp[n].id, sizeof(tmp[n].id), "%s", id->valuestring);
            if (cJSON_IsString(name) && name->valuestring && name->valuestring[0]) {
                snprintf(tmp[n].name, sizeof(tmp[n].name), "%s", name->valuestring);
            } else {
                snprintf(tmp[n].name, sizeof(tmp[n].name), "%s", id->valuestring);
            }
            tmp[n].is_active = cJSON_IsTrue(active);
            n++;
        }
    }
    cJSON_Delete(root);

    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        memcpy(s_devices, tmp, sizeof(tmp));
        s_device_count = n;
        s_devices_revision++;
        xSemaphoreGive(s_mutex);
    } else {
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Spotify devices refreshed: %d", n);
    return ESP_OK;
}

// =============================================================================
// Public API — Album Art Fetch
// =============================================================================

esp_err_t spotify_client_fetch_album_art(const char *url, uint8_t **out_buf,
                                          size_t *out_size)
{
    if (!url || !out_buf || !out_size) return ESP_ERR_INVALID_ARG;

    *out_buf = NULL;
    *out_size = 0;

    if (!s_player_mutex) return ESP_FAIL;

    /* Hold the player mutex so prepare_shutdown waits for this request too. */
    if (xSemaphoreTake(s_player_mutex, portMAX_DELAY) != pdTRUE) {
        return ESP_FAIL;
    }
    if (s_player_shutdown) {
        xSemaphoreGive(s_player_mutex);
        return ESP_FAIL;
    }

    /* Shared binary fetch shell (client setup, manual redirect chain — Spotify's
     * CDN art URLs do 30x — sizing, read loop). REJECT: an art image over the
     * cap is refused rather than truncated. probe_overflow keeps INTEG-7: with
     * no Content-Length the buffer is sized to the cap, so an exactly-full
     * buffer is checked for a further byte and rejected rather than handed to
     * the decoder as a partial JPEG. shrink_to_fit returns the over-allocated
     * no-Content-Length buffer at its real size. */
    const http_fetch_binary_opts_t bopts = {
        .timeout_ms = SPOTIFY_HTTP_TIMEOUT_MS,
        .use_tls_bundle = true,
        .max_redirects = SPOTIFY_ART_MAX_REDIRECTS,
        .max_size = SPOTIFY_ART_MAX_SIZE,
        .oversize = HTTP_BIN_OVERSIZE_REJECT,
        .shrink_to_fit = true,
        .probe_overflow = true,
        .label = "Album art",
    };

    esp_err_t err = http_fetch_binary(url, &bopts, out_buf, out_size);

    /* The player mutex is held across the whole request so prepare_shutdown()
     * waits for it, exactly as before. */
    xSemaphoreGive(s_player_mutex);

    if (err != ESP_OK) return ESP_FAIL;

    ESP_LOGD(TAG, "Album art fetched: %zu bytes from %s", *out_size, url);
    return ESP_OK;
}

// =============================================================================
// Public API — Connection Cleanup
// =============================================================================

void spotify_client_destroy_connection(void)
{
    if (s_player_mutex && xSemaphoreTake(s_player_mutex, portMAX_DELAY) == pdTRUE) {
        player_conn_destroy();
        xSemaphoreGive(s_player_mutex);
    } else {
        player_conn_destroy();
    }
}

void spotify_client_prepare_shutdown(void)
{
    if (!s_player_mutex) {
        return;
    }

    /* Bounded wait: the in-flight request is capped by SPOTIFY_HTTP_TIMEOUT_MS,
     * so 15s is long enough for it to finish. */
    if (xSemaphoreTake(s_player_mutex, pdMS_TO_TICKS(15000)) == pdTRUE) {
        s_player_shutdown = true;
        player_conn_destroy();
        xSemaphoreGive(s_player_mutex);
    } else {
        /* Contract requires the handle destroyed on return; force it. */
        ESP_LOGW(TAG, "prepare_shutdown: mutex wait timed out — forcing teardown");
        s_player_shutdown = true;
        player_conn_destroy();
    }
}
