#pragma once

/**
 * @file spotify_client.h
 * @brief Spotify Web API client — playback state, controls, and album art fetching.
 *
 * Uses esp_http_client with TLS (esp_crt_bundle) for all Spotify API calls.
 * Bearer tokens come from spotify_auth module. Playback state is cached
 * behind a mutex for thread-safe access from the poll task and UI.
 */

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SPOTIFY_MAX_TITLE_LEN    128
#define SPOTIFY_MAX_ARTIST_LEN   128
#define SPOTIFY_MAX_ALBUM_LEN    128
#define SPOTIFY_MAX_ART_URL_LEN  256
#define SPOTIFY_MAX_TRACK_ID_LEN 64
#define SPOTIFY_MAX_DEVICE_ID_LEN 64
#define SPOTIFY_MAX_DEVICE_NAME_LEN 48
#define SPOTIFY_MAX_DEVICES       6

typedef struct {
    bool is_playing;
    bool is_active;                              // Spotify has an active device
    char track_title[SPOTIFY_MAX_TITLE_LEN];
    char artist_name[SPOTIFY_MAX_ARTIST_LEN];
    char album_name[SPOTIFY_MAX_ALBUM_LEN];
    char album_art_url[SPOTIFY_MAX_ART_URL_LEN]; // 640x640 image URL
    char track_id[SPOTIFY_MAX_TRACK_ID_LEN];     // For change detection
    char device_id[SPOTIFY_MAX_DEVICE_ID_LEN];   // Currently active Connect device
    char device_name[SPOTIFY_MAX_DEVICE_NAME_LEN];
    int progress_ms;                             // Current playback position
    int duration_ms;                             // Track duration
    int volume_percent;                          // Active device volume (0-100)
    bool has_volume;                             // volume_percent came from API
    int64_t fetched_at_ms;                       // esp_timer_get_time()/1000 when fetched
} spotify_playback_t;

/** One Spotify Connect device from GET /me/player/devices. */
typedef struct {
    char id[SPOTIFY_MAX_DEVICE_ID_LEN];
    char name[SPOTIFY_MAX_DEVICE_NAME_LEN];
    bool is_active;
} spotify_device_info_t;

typedef enum {
    SPOTIFY_ACTION_PLAY,
    SPOTIFY_ACTION_PAUSE,
    SPOTIFY_ACTION_NEXT,
    SPOTIFY_ACTION_PREV,
    /* Transfer playback to the currently stored target device. The target id
     * itself lives in spotify_client (set by the web handler before enqueue),
     * so the queue element stays a bare enum. */
    SPOTIFY_ACTION_TRANSFER,
    /* Fetch the Connect-device list and update the cache; the poll task also
     * refreshes the on-device picker when the fetch completes. */
    SPOTIFY_ACTION_REFRESH_DEVICES,
    /* Apply the staged device volume (see spotify_client_stage_volume). */
    SPOTIFY_ACTION_VOLUME,
} spotify_action_t;

/** Action queue — poll task or web handler can enqueue, poll task dequeues */
extern QueueHandle_t spotify_action_queue;

/**
 * Initialize Spotify client (creates mutex and action queue).
 * Call once at startup before any other spotify_client functions.
 */
void spotify_client_init(void);

/**
 * Fetch currently playing track from Spotify API.
 * @param out  Filled with playback data on success
 * @return ESP_OK if playing, ESP_ERR_NOT_FOUND if nothing playing (204),
 *         ESP_FAIL on API/auth error
 */
esp_err_t spotify_client_get_currently_playing(spotify_playback_t *out);

/**
 * Get a thread-safe copy of the last successfully fetched playback state.
 * @param out  Destination struct (copied under mutex)
 */
void spotify_client_get_cached_playback(spotify_playback_t *out);

/** Clear the cached playback state (account switch / presence pause). */
void spotify_client_clear_cached_playback(void);

/** Clear the cached Connect-device list after an account switch. */
void spotify_client_clear_devices(void);

/**
 * Playback controls. All return ESP_OK on 2xx response from Spotify.
 */
esp_err_t spotify_client_play(void);
esp_err_t spotify_client_pause(void);
esp_err_t spotify_client_next(void);
esp_err_t spotify_client_previous(void);
/** Set the active/target device volume (0-100). */
esp_err_t spotify_client_set_volume(int volume_percent);

/**
 * Fetch GET /me/player/devices and copy the raw JSON body into a PSRAM buffer.
 * Caller frees *out_json with heap_caps_free(). Used by the web device picker.
 */
esp_err_t spotify_client_get_devices_json(char **out_json, size_t *out_len);

/** Select the Spotify Connect device controls target ("" = active device). */
esp_err_t spotify_client_set_target_device(const char *device_id);

/** Copy the target device id ("" = active device). */
void spotify_client_get_target_device(char *buf, size_t buf_size);

/** True when the last poll saw active playback on the linked account. Safe from
 *  any task; used by the nav arbiter's Spotify home override. */
bool spotify_client_is_playing_cached(void);

/** Transfer playback to @p device_id (PUT /me/player) and make it the target. */
esp_err_t spotify_client_transfer(const char *device_id);

/** Stage a target for the next SPOTIFY_ACTION_TRANSFER. An empty string clears
 *  the target without a network transfer. Lets the LVGL task hand off work
 *  without touching NVS or the shared TLS session itself. */
void spotify_client_stage_transfer(const char *device_id);

/** Take (and clear) the staged transfer target, if one was staged.
 *  @return true if a staged target was consumed (may be an empty string). */
bool spotify_client_take_staged_transfer(char *buf, size_t buf_size);

/** Stage a volume for the next SPOTIFY_ACTION_VOLUME. The poll task consumes
 *  the latest staged value, so queueing the action per drag tick never sends
 *  stale intermediate percentages. */
void spotify_client_stage_volume(int volume_percent);

/** Take (and clear) the staged volume value (0-100).
 *  @return true if a value was staged. */
bool spotify_client_take_staged_volume(int *volume_out);

/** Fetch GET /me/player/devices on the poll task and update the cached list.
 *  Bumps the revision counter on every successful refresh. */
esp_err_t spotify_client_refresh_devices(void);

/** Copy the cached Connect-device list. @return number copied (<= max_count). */
int spotify_client_get_devices(spotify_device_info_t *out, int max_count);

/** Monotonic cache revision; compare to detect a completed refresh. */
uint32_t spotify_client_devices_revision(void);

/**
 * Fetch album art JPEG from the given URL.
 * @param url       HTTPS URL of album art (from spotify_playback_t.album_art_url)
 * @param out_buf   Receives heap_caps_malloc'd JPEG buffer (caller frees with free())
 * @param out_size  Receives JPEG size in bytes
 * @return ESP_OK on success
 */
esp_err_t spotify_client_fetch_album_art(const char *url, uint8_t **out_buf,
                                          size_t *out_size);

/**
 * Destroy the persistent keep-alive HTTP client, freeing its TLS session memory.
 * Called when leaving the Spotify page to reclaim internal DMA heap for other
 * TLS connections (NINA WebSockets, etc.). Will be lazily recreated on next poll.
 */
void spotify_client_destroy_connection(void);

/**
 * Quiesce the Spotify client for teardown (e.g. before OTA reclaims network
 * resources). Blocks until any in-flight Spotify HTTP request completes
 * (bounded wait ~15 s), then destroys the persistent player handle. On return,
 * no Spotify HTTP request is in flight and the handle is destroyed. Subsequent
 * requests are rejected until the next successful currently-playing poll
 * recreates the handle.
 */
void spotify_client_prepare_shutdown(void);

#ifdef __cplusplus
}
#endif
