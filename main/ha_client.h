#pragma once

/**
 * @file ha_client.h
 * @brief Home Assistant client for the customizable HA dashboard page.
 *
 * The dashboard layout is parsed with main/ha_dashboard.c (pure schema/grid
 * module). Each poll:
 *   1. parse the saved layout (new 4x4 grid schema, legacy rows migrated),
 *   2. DE-DUPE unique entity_ids,
 *   3. fetch GET {base}/api/states/{entity_id} for each UNIQUE entity
 *      SEQUENTIALLY (never concurrent -- respect the ~9-socket ceiling),
 *      reusing one keep-alive slot,
 *   4. project every tile's entity into a presentation-ready ha_entity_view_t.
 * "unavailable"/"unknown"/missing => view.available=false (renderer shows --).
 * Auth: build "Authorization: Bearer <token>" and pass via
 * http_fetch_opts_t.extra_header (mirrors json_client's extra_header path,
 * avoiding any dependency on http_fetch's internal bearer buffer size).
 *
 * Service calls (tile taps / sliders) are queued from the LVGL task with
 * ha_client_request_service() and drained by ha_client_process_pending() on the
 * poll task, so networking never runs on the LVGL task.
 *
 * Single-owner: only ha_poll_task calls ha_client_poll()/process_pending(); the
 * keep-alive slot needs no locking. Data publish is mutex-protected.
 *
 * Transport choice: REST polling, not WebSocket. The device already runs a
 * REST client for this page and the ~9-socket ceiling, TLS handshake memory on
 * the poll task and the extra ~30 KB websocket client stack make a persistent
 * HA WebSocket a poor fit for this firmware. Polling every 5-300 s (config)
 * gives the same state freshness for a wall dashboard at a fraction of the RAM
 * and connection cost; service calls still POST immediately after a tap.
 */

#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "cJSON.h"
#include "ha_dashboard.h"

typedef struct {
    bool    connected;                                 /* last poll reached host + parsed >=1 entity */
    bool    ever_ok;                                   /* latched true on the first successful poll */
    uint16_t fail_count;                               /* consecutive failed polls, saturates */
    int64_t last_poll_ms;
    SemaphoreHandle_t mutex;

    /* Parsed layout snapshot + one projected view per tile (index-aligned with
     * layout.tiles). Published together under the mutex. */
    ha_dashboard_t  layout;
    ha_entity_view_t views[HA_DASH_MAX_TILES];
    bool             view_valid[HA_DASH_MAX_TILES];
    int              tile_count;
    uint32_t         layout_gen;   /* bumped whenever a new layout is published */

    /* Local Spotify-capable players (Cast / Android TV / Apple TV), fetched on
     * demand when a media card opens its device sheet. Kept separate from the
     * tile views because the list is home-wide, not per entity. */
    ha_local_media_t local_media[HA_LOCAL_MEDIA_MAX];
    uint8_t          local_media_count;
    uint32_t         local_media_gen;    /* bumped on every completed attempt */
    bool             local_media_loaded; /* an attempt finished (ok or not) */

    /* Home-wide status snapshot (persistent notifications + running timers)
     * used by the HA head bar and Status card. Polled at a slow cadence. */
    ha_status_t      status;
    uint32_t         status_gen;
    bool             status_loaded;
} ha_data_t;

/** A queued service call. Built by the LVGL tile callbacks, executed by the
 *  poll task. Only the fields with a has_* flag set are sent. */
typedef struct {
    char domain[32];
    char service[40];
    char entity_id[HA_DASH_ENTITY_LEN];
    bool has_brightness;
    int  brightness;        /* 0..255 */
    bool has_temperature;
    float temperature;
    bool has_percentage;
    int  percentage;        /* 0..100 */
    bool has_humidity;
    int  humidity;          /* 0..100 (humidifier.set_humidity) */
    bool has_hvac_mode;
    char hvac_mode[24];
    bool has_position;
    int  position;          /* 0..100 */
    bool has_source;
    char source[48];        /* media_player.select_source */
    bool has_media;         /* media_player.play_media (launch app on a device) */
    char media_content_type[16];
    char media_content_id[80];
    bool has_value;         /* number.set_value / input_number.set_value */
    float value;
    bool has_option;        /* select.select_option / input_select.select_option */
    char option[HA_VIEW_OPTION_LEN];
    bool has_volume_level;  /* media_player.volume_set (0.0..1.0) */
    float volume_level;
    bool has_tilt;          /* cover.set_cover_tilt_position (0..100) */
    int tilt_position;
    bool has_datetime;      /* datetime.set_datetime / input_datetime.set_datetime */
    char dt_date[16];       /* YYYY-MM-DD, empty = omit */
    char dt_time[16];       /* HH:MM:SS, empty = omit */
    bool has_color_temp;    /* light.turn_on color_temp_kelvin */
    int  color_temp_kelvin;
    bool has_duration;      /* timer.change duration string */
    char duration[16];
} ha_service_call_t;

/** Callback used by ha_client_poll_cameras() to hand a fetched JPEG to the UI
 *  task. @p jpg is a PSRAM buffer owned by the client for the duration of the
 *  call only; the callback must copy or decode it before returning. */
typedef void (*ha_camera_offer_cb)(const char *entity_id,
                                   const uint8_t *jpg, size_t len, void *ctx);

/** Callback used by ha_client_poll_media_art() to hand a fetched album cover
 *  to the UI task. @p jpg is a PSRAM buffer owned by the client for the
 *  duration of the call only; the callback must copy or decode it before
 *  returning. Returns true when the cover was applied; false makes the client
 *  retry on the next poll instead of caching a decode/tile-lookup failure. */
typedef bool (*ha_media_art_offer_cb)(const char *entity_id,
                                      const uint8_t *jpg, size_t len, void *ctx);

/** Init ha_data_t (creates mutex + service queue). Call once before polling. */
void ha_client_init(ha_data_t *data);

/** Lock/unlock the data struct. */
bool ha_client_lock(ha_data_t *data, int timeout_ms);
void ha_client_unlock(ha_data_t *data);

/**
 * Poll all configured HA entities and project every tile.
 *  - base_url: scheme+host+port (no path); appends "/api/states/<entity_id>".
 *  - token: RAW long-lived token; wrapped as Authorization: Bearer.
 *  - tiles_config_json: ha_tiles NVS blob (new grid schema or legacy rows).
 * On any transport/parse failure of ALL entities, sets data->connected=false
 * and bumps fail_count, leaving the last good views in place. A poll that
 * fetches at least one entity sets connected=true, latches ever_ok and clears
 * fail_count. An empty layout publishes a clean healthy zero-tile state.
 */
void ha_client_poll(const char *base_url, const char *token,
                    const char *tiles_config_json, ha_data_t *data);

/** Drop the cached parsed layout. Call when the ha_tiles config changes. */
void ha_client_invalidate_config_cache(void);

/**
 * Page-active gate for keep-alive teardown. Call on every HA page enter/leave
 * transition (tasks.c). On leave, destroys the keep-alive conn slot.
 */
void ha_client_set_page_active(bool active);

/**
 * Single-entity live fetch -- used by the /api/ha-probe handler (one-shot, safe
 * from the httpd worker task). Returns the parsed entity JSON (caller must
 * cJSON_Delete) or NULL on failure.
 */
cJSON *ha_client_fetch_entity(const char *base_url, const char *token,
                              const char *entity_id);

/** State string length returned by the batch presence fetch. */
#define HA_ENTITY_STATE_LEN 32

/** One entry from ha_client_fetch_entity_states(). */
typedef struct {
    bool ok;                         /* entity fetched and state parsed */
    char state[HA_ENTITY_STATE_LEN]; /* HA state string ("" when !ok) */
} ha_entity_state_t;

/**
 * Fetch several entity states over ONE keep-alive connection.
 *
 * Used by the Spotify presence gate so a 1-3 account binding poll costs a
 * single TLS handshake. Aborts early on transport/authentication failure so a
 * powered-off HA host cannot stall the caller once per entity. Returns the
 * number of entities successfully parsed; every out[] entry is initialized.
 */
int ha_client_fetch_entity_states(const char *base_url, const char *token,
                                  const char *const *entity_ids, int count,
                                  ha_entity_state_t *out);

/**
 * GET /api/states -- the full entity list, for the web builder's dropdown.
 * One-shot, safe from the httpd worker task. Returns the parsed array (caller
 * must cJSON_Delete) or NULL on failure.
 */
cJSON *ha_client_fetch_states(const char *base_url, const char *token);

/**
 * Credentials check -- used by /api/ha-test (one-shot, safe from httpd worker).
 * Fetches GET {base_url}/api/config with Bearer auth. Returns the upstream HTTP
 * status code, or 0 when no response ever arrived. On HTTP 200 with a parseable
 * body, *out_json receives the parsed JSON (caller must cJSON_Delete).
 */
int ha_client_fetch_config(const char *base_url, const char *token,
                           cJSON **out_json);

/**
 * Queue a service call for the poll task. Safe to call from the LVGL task:
 * never blocks on the network, drops the call (with a warning) if the queue is
 * full. The caller should also wake the poll task (ha_kick_poll in tasks.h).
 */
void ha_client_request_service(const ha_service_call_t *call);

/**
 * Ask the poll task to refresh the local Spotify-capable device list on its
 * next pass. Lock-free: safe from the LVGL task while the poll task holds the
 * data mutex (taking that mutex from an LVGL callback would invert the
 * mutex/display-lock order). The request is coalesced; a failed fetch still
 * marks the list as loaded so the UI stops showing a spinner.
 */
void ha_client_request_local_media(void);

/**
 * Copy the last published local-device list without taking the HA data mutex.
 * Used by the Spotify page, which runs on the LVGL task and must not invert the
 * mutex/display-lock order. Returns the number of entries copied, or 0 while a
 * publish is in flight (the caller can retry on its next tick).
 */
int ha_client_copy_local_media(ha_local_media_t *out, int max_count);

/** Generation of the lock-free local-device snapshot; bumps on every attempt. */
uint32_t ha_client_local_media_gen(void);

/**
 * Automatic-brightness light sensor: the scheduler registers one HA entity and
 * asks for a sample each minute. The poll task fetches it on its keep-alive
 * connection (even during a short burst while no HA page is visible) and
 * publishes the numeric state lock-free. A non-numeric/unavailable state is
 * published as invalid so the caller falls back to solar elevation.
 */
void ha_client_set_watch_entity(const char *entity_id);
void ha_client_request_watch(void);
void ha_client_get_watch(float *lux, int64_t *sample_ms, bool *valid);

/**
 * Drain queued service calls and POST each to
 * {base}/api/services/<domain>/<service>. Runs on the poll task only.
 * Returns the number of calls successfully delivered.
 */
int ha_client_process_pending(const char *base_url, const char *token);

/**
 * Fetch periodic JPEG snapshots for every camera/image tile on @p visible_page
 * and hand each to @p offer. Runs on the poll task only; no LVGL calls. @p data
 * is read under its mutex only long enough to copy the layout. Tiles on hidden
 * sub-pages are skipped so a camera the user cannot see costs no traffic,
 * decode CPU or PSRAM.
 */
void ha_client_poll_cameras(const char *base_url, const char *token,
                            ha_data_t *data, int visible_page,
                            ha_camera_offer_cb offer, void *ctx);

/**
 * Fetch the album artwork for every visible media_player tile on
 * @p visible_page and hand each JPEG to @p offer. Uses the entity_picture
 * attribute already published by ha_client_poll(), so no extra state fetch is
 * made. Artwork is only re-fetched when the image's cache key changes -- HA
 * re-signs the URL on state updates, so hashing the raw URL would download the
 * same cover every poll. Runs on the poll task only; no LVGL calls.
 */
void ha_client_poll_media_art(const char *base_url, const char *token,
                              ha_data_t *data, int visible_page,
                              ha_media_art_offer_cb offer, void *ctx);

/** Forget the artwork cache so every visible media tile is fetched again
 *  (used when the page tree is rebuilt or the layout changes). */
void ha_client_invalidate_media_art_cache(void);
