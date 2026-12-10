/**
 * @file ha_client.c
 * @brief Home Assistant client for the customizable HA dashboard page.
 *
 * Uses http_fetch's shared fetcher. Within ha_client_poll a module-static
 * keep-alive slot (s_conn) is reused across the sequential per-entity fetches.
 * Only ha_poll_task ever calls ha_client_poll(), but the slot is also DESTROYED
 * from data_update_task when the page is left (a drained-parked slot holds an
 * OPEN socket, and the page-gated poll loop stops running), so conn use is
 * guarded by s_conn_mux -- mirrors octoprint_client.
 *
 * The PUBLIC one-shot fetchers (ha_client_fetch_entity / _fetch_states /
 * _fetch_config / _fetch_camera) use conn=NULL so the httpd worker task can
 * call them without touching the poll task's keep-alive slot.
 */

#include "ha_client.h"
#include "http_fetch.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "cJSON.h"
#include <string.h>
#include <strings.h>   /* strncasecmp / strcasecmp */
#include <stdlib.h>
#include <math.h>
#include <stdatomic.h>

static const char *TAG = "ha_client";

/* Maximum response size (PSRAM), protective cap. A single HA entity is tiny
 * (~0.5-2.6 KB), but keep JSON's protective cap: a response over this is
 * truncated -> parse fails -> the tile shows unresolved rather than OOM. */
#define HA_RESPONSE_BUF_SIZE   262144

/* Full /api/states dump for the builder dropdown (can be several hundred KB on
 * a busy install). */
#define HA_STATES_BUF_SIZE     1048576

/* HTTP timeout for HA state requests */
#define HA_HTTP_TIMEOUT_MS     10000

/* Longest entity_id we store per de-dupe slot. */
#define HA_ENTITY_ID_LEN       128

/* Camera snapshot cap: a 720p JPEG is well under 1 MB; reject anything larger
 * rather than allocate unbounded PSRAM. */
#define HA_CAMERA_MAX_BYTES    (2u * 1024u * 1024u)

/* Service queue depth. A tap that cannot enqueue is dropped with a warning. */
#define HA_SERVICE_QUEUE_LEN   8

/* Cached parsed layout + its source string -- avoids re-parsing and re-walking
 * the layout on every poll cycle. */
static ha_dashboard_t s_cached_layout;
static char          *s_cached_layout_str = NULL;
static bool           s_cached_layout_ok = false;

/* Persistent keep-alive slot; lazily created on first poll, destroyed when the
 * HA page is left so the parked OPEN socket does not sit against the
 * ~9-connection ceiling while the page is hidden. */
static http_fetch_conn_t *s_conn = NULL;

/* Serialises conn-slot destruction against a poll in flight (mirrors
 * octoprint_client). */
static SemaphoreHandle_t s_conn_mux = NULL;

/* Page gate for the teardown; written by data_update_task, read here. */
static _Atomic bool s_page_active = false;

/* Last successfully fetched album-art key per tile index. HA re-signs the
 * entity_picture URL on state writes, so this stores a hash of the stable
 * cache token instead of the whole URL. Cleared when the page tree is rebuilt
 * or the layout changes. */
static uint32_t s_media_art_key[HA_DASH_MAX_TILES];

/* Persistent poll scratch in PSRAM. Only ha_poll_task calls ha_client_poll()
 * and ha_client_poll_media_art(), so a single buffer each can be reused
 * instead of allocating ~10 KB per poll (heap churn / fragmentation). */
static ha_entity_view_t *s_view_scratch;
static char             *s_art_scratch;
/* Retry backoff for a cover that failed to download/decode, so a broken URL
 * cannot re-request on every poll. */
static int64_t  s_media_art_fail_ms[HA_DASH_MAX_TILES];
#define MEDIA_ART_RETRY_MS 30000

/* Queued service calls (producer: LVGL task, consumer: poll task). */
static QueueHandle_t s_service_q = NULL;

/* Set by the LVGL task when a media device sheet opens; consumed by the poll
 * task. A plain volatile flag (not the data mutex) keeps the LVGL callback from
 * taking the HA mutex while the UI loop holds it and waits for the display
 * lock. */
static volatile bool s_local_media_request = false;

/* Lock-free mirror of the local-device list for the native Spotify page. That
 * page runs on the LVGL task and cannot take the HA data mutex (it would invert
 * the mutex/display-lock order), so the poll task also publishes the list here.
 * Writers are single (poll task); readers cope with a torn copy by returning
 * -1 and retrying next tick. */
static ha_local_media_t s_local_pub[HA_LOCAL_MEDIA_MAX];
static volatile uint8_t  s_local_pub_count = 0;
static volatile uint32_t s_local_pub_gen = 0;

/* One automatic-brightness light-sensor entity, fetched by the poll task on
 * request. Same lock-free contract as the local-device mirror above: the UI
 * task only reads the published sample, never the HA data mutex. */
#define HA_WATCH_ENTITY_LEN 96
static portMUX_TYPE s_watch_mux = portMUX_INITIALIZER_UNLOCKED;
static char    s_watch_entity[HA_WATCH_ENTITY_LEN];
static float   s_watch_lux = 0.0f;
static int64_t s_watch_ms = 0;
static bool    s_watch_valid = false;
static volatile bool s_watch_request = false;

/* Forward declarations (prototype-before-use under -Werror). */
static void   conn_teardown_if_page_left(void);
static cJSON *fetch_path_core(const char *base_url, const char *token,
                              const char *path, http_fetch_conn_t *conn,
                              int *status_out);
static cJSON *fetch_entity_core(const char *base_url, const char *token,
                                const char *entity_id, http_fetch_conn_t *conn);
static bool   fetch_binary_core(const char *base_url, const char *token,
                                const char *path, uint8_t **out_buf,
                                size_t *out_len);
static bool   call_service_core(const char *base_url, const char *token,
                                const ha_service_call_t *call);

/* HA template that lists local players able to launch Spotify. Kept to a
 * single short line with single-quoted Jinja strings so it can be embedded in
 * the JSON request body without escaping. */
#define HA_LOCAL_MEDIA_TEMPLATE \
    "{% set ns = namespace(i=[]) %}" \
    "{% for s in states.media_player %}" \
    "{% if not is_state(s.entity_id,'unavailable') %}" \
    "{% set p = 'cast' if s.entity_id in integration_entities('cast') else " \
    "('androidtv' if s.entity_id in integration_entities('androidtv_remote') else " \
    "('appletv' if s.entity_id in integration_entities('apple_tv') else '')) %}" \
    "{% if p %}{% set ns.i = ns.i + [[s.entity_id, s.name, p]] %}{% endif %}" \
    "{% endif %}{% endfor %}{{ ns.i | tojson }}"

// =============================================================================
// Mutex / queue setup
// =============================================================================

void ha_client_init(ha_data_t *data) {
    if (!data) {
        return;
    }
    memset(data, 0, sizeof(ha_data_t));
    data->connected = false;
    data->tile_count = 0;
    data->last_poll_ms = 0;
    data->mutex = xSemaphoreCreateMutex();
    if (!s_conn_mux) {
        s_conn_mux = xSemaphoreCreateMutex();
    }
    if (!s_service_q) {
        s_service_q = xQueueCreate(HA_SERVICE_QUEUE_LEN, sizeof(ha_service_call_t));
    }
}

/**
 * Destroy the keep-alive slot once the page has been left. Caller MUST hold
 * s_conn_mux. No-op while the page is active.
 */
static void conn_teardown_if_page_left(void) {
    if (atomic_load(&s_page_active)) {
        return;
    }
    if (s_conn) {
        http_fetch_conn_destroy(s_conn);
        s_conn = NULL;
    }
}

void ha_client_set_page_active(bool active) {
    atomic_store(&s_page_active, active);
    if (active) {
        return;
    }
    if (s_conn_mux && xSemaphoreTake(s_conn_mux, 0) == pdTRUE) {
        conn_teardown_if_page_left();
        xSemaphoreGive(s_conn_mux);
    }
}

bool ha_client_lock(ha_data_t *data, int timeout_ms) {
    if (!data || !data->mutex) {
        return false;
    }
    return xSemaphoreTake(data->mutex, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void ha_client_unlock(ha_data_t *data) {
    if (data && data->mutex) {
        xSemaphoreGive(data->mutex);
    }
}

// =============================================================================
// Layout cache -- parse-once, copy out
// =============================================================================

void ha_client_invalidate_config_cache(void) {
    if (s_cached_layout_str) {
        heap_caps_free(s_cached_layout_str);
        s_cached_layout_str = NULL;
    }
    s_cached_layout_ok = false;
    memset(&s_cached_layout, 0, sizeof(s_cached_layout));
    ha_client_invalidate_media_art_cache();
}

void ha_client_invalidate_media_art_cache(void) {
    memset(s_media_art_key, 0, sizeof(s_media_art_key));
    memset(s_media_art_fail_ms, 0, sizeof(s_media_art_fail_ms));
}

/**
 * Parse @p json into @p out, using the module cache when the string is
 * unchanged. Always fills @p out (empty layout on parse failure). Returns the
 * tile count.
 */
static int get_layout(const char *json, ha_dashboard_t *out) {
    if (!out) {
        return 0;
    }
    if (!json || json[0] == '\0') {
        memset(out, 0, sizeof(*out));
        out->version = HA_DASH_SCHEMA_VERSION;
        out->cols = HA_DASH_GRID_COLS;
        out->rows = HA_DASH_GRID_ROWS;
        return 0;
    }

    if (s_cached_layout_ok && s_cached_layout_str &&
        strcmp(s_cached_layout_str, json) == 0) {
        *out = s_cached_layout;
        return out->count;
    }

    ha_dashboard_t parsed;
    char err[96];
    if (ha_dashboard_parse(json, &parsed, err, sizeof(err)) != 0) {
        ESP_LOGW(TAG, "ha_tiles parse failed: %s", err);
        memset(&parsed, 0, sizeof(parsed));
        parsed.version = HA_DASH_SCHEMA_VERSION;
        parsed.cols = HA_DASH_GRID_COLS;
        parsed.rows = HA_DASH_GRID_ROWS;
    }

    size_t len = strlen(json) + 1;
    char *copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (copy) {
        memcpy(copy, json, len);
        if (s_cached_layout_str) {
            heap_caps_free(s_cached_layout_str);
        }
        s_cached_layout_str = copy;
        s_cached_layout = parsed;
        s_cached_layout_ok = true;
    }

    *out = parsed;
    return out->count;
}

// =============================================================================
// HTTP helpers
// =============================================================================

static void build_auth_header(const char *token, char *auth, size_t auth_len) {
    auth[0] = '\0';
    if (token && token[0] != '\0') {
        int an = snprintf(auth, auth_len, "Authorization: Bearer %s", token);
        if (an <= 0 || an >= (int)auth_len) {
            ESP_LOGW(TAG, "HA auth header truncated");
            auth[0] = '\0';
        }
    }
}

static cJSON *fetch_path_core(const char *base_url, const char *token,
                              const char *path, http_fetch_conn_t *conn,
                              int *status_out) {
    if (!base_url || base_url[0] == '\0' || !path) {
        return NULL;
    }

    /* Strip trailing slashes so base + "/" + path never doubles up. */
    char base[288];
    size_t blen = strnlen(base_url, sizeof(base) - 1);
    if (blen >= sizeof(base)) {
        blen = sizeof(base) - 1;
    }
    memcpy(base, base_url, blen);
    base[blen] = '\0';
    while (blen > 0 && base[blen - 1] == '/') {
        base[--blen] = '\0';
    }

    char url[640];
    int un = snprintf(url, sizeof(url), "%s/%s", base, path);
    if (un <= 0 || un >= (int)sizeof(url)) {
        ESP_LOGW(TAG, "HA URL truncated for path %s", path);
        return NULL;
    }

    char auth[288];
    build_auth_header(token, auth, sizeof(auth));
    bool is_https = (strncasecmp(url, "https", 5) == 0);

    http_fetch_opts_t opts = {
        .timeout_ms = HA_HTTP_TIMEOUT_MS,
        .use_tls_bundle = is_https,
        .max_redirects = 3,
        .max_attempts = 1,
        .max_response_bytes = HA_RESPONSE_BUF_SIZE,
        .extra_header = (auth[0] != '\0') ? auth : NULL,
        .conn = conn,
        .status_out = status_out,
    };

    char *buffer = NULL;
    size_t total_read = 0;
    esp_err_t err = http_fetch_text(url, &opts, &buffer, &total_read);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HA fetch failed for %s: %s", path, esp_err_to_name(err));
        return NULL;
    }
    if (total_read == 0) {
        ESP_LOGW(TAG, "HA: empty response for %s", path);
        heap_caps_free(buffer);
        return NULL;
    }

    cJSON *json = cJSON_Parse(buffer);
    heap_caps_free(buffer);
    if (!json) {
        ESP_LOGW(TAG, "HA: failed to parse response for %s", path);
        return NULL;
    }
    return json;
}

/** Build "api/states/<entity_id>" and fetch it. Status is not reported. */
static cJSON *fetch_entity_core(const char *base_url, const char *token,
                                const char *entity_id, http_fetch_conn_t *conn) {
    if (!entity_id || entity_id[0] == '\0') {
        return NULL;
    }
    char path[192];
    int pn = snprintf(path, sizeof(path), "api/states/%s", entity_id);
    if (pn <= 0 || pn >= (int)sizeof(path)) {
        ESP_LOGW(TAG, "HA entity path truncated: %s", entity_id);
        return NULL;
    }
    return fetch_path_core(base_url, token, path, conn, NULL);
}

/**
 * POST {base}/api/template and return the rendered text (heap_caps buffer,
 * caller frees). NULL on transport/status/empty failure. Runs on the poll task
 * and shares its keep-alive conn, so the device sheet costs no extra TLS
 * handshake.
 */
static char *fetch_template_core(const char *base_url, const char *token,
                                  http_fetch_conn_t *conn,
                                  const char *template_text) {
    if (!base_url || base_url[0] == '\0' || !template_text) {
        return NULL;
    }

    char body[768];
    int bn = snprintf(body, sizeof(body), "{\"template\":\"%s\"}", template_text);
    if (bn <= 0 || bn >= (int)sizeof(body)) {
        ESP_LOGW(TAG, "HA template body too large");
        return NULL;
    }

    char base[288];
    size_t blen = strnlen(base_url, sizeof(base) - 1);
    if (blen >= sizeof(base)) {
        blen = sizeof(base) - 1;
    }
    memcpy(base, base_url, blen);
    base[blen] = '\0';
    while (blen > 0 && base[blen - 1] == '/') {
        base[--blen] = '\0';
    }

    char url[640];
    int un = snprintf(url, sizeof(url), "%s/api/template", base);
    if (un <= 0 || un >= (int)sizeof(url)) {
        return NULL;
    }

    char auth[288];
    build_auth_header(token, auth, sizeof(auth));
    bool is_https = (strncasecmp(url, "https", 5) == 0);
    int status = 0;

    http_fetch_opts_t opts = {
        .timeout_ms = HA_HTTP_TIMEOUT_MS,
        .use_tls_bundle = is_https,
        .max_redirects = 0,
        .max_attempts = 1,
        .max_response_bytes = 4096,
        .extra_header = (auth[0] != '\0') ? auth : NULL,
        .post_body = body,
        .content_type = "application/json",
        .conn = conn,
        .status_out = &status,
    };

    char *buf = NULL;
    size_t len = 0;
    esp_err_t err = http_fetch_text(url, &opts, &buf, &len);
    if (err != ESP_OK || status < 200 || status >= 300 || !buf || len == 0) {
        ESP_LOGW(TAG, "HA template fetch failed (status %d): %s",
                 status, esp_err_to_name(err));
        if (buf) heap_caps_free(buf);
        return NULL;
    }
    return buf;
}

static bool fetch_binary_core(const char *base_url, const char *token,
                              const char *path, uint8_t **out_buf,
                              size_t *out_len) {
    if (!base_url || base_url[0] == '\0' || !path || !out_buf || !out_len) {
        return false;
    }
    *out_buf = NULL;
    *out_len = 0;

    char url[640];
    bool absolute = (strncasecmp(path, "http://", 7) == 0 ||
                     strncasecmp(path, "https://", 8) == 0);
    if (absolute) {
        int un = snprintf(url, sizeof(url), "%s", path);
        if (un <= 0 || un >= (int)sizeof(url)) {
            ESP_LOGW(TAG, "HA binary URL truncated for path %s", path);
            return false;
        }
    } else {
        char base[288];
        size_t blen = strnlen(base_url, sizeof(base) - 1);
        if (blen >= sizeof(base)) {
            blen = sizeof(base) - 1;
        }
        memcpy(base, base_url, blen);
        base[blen] = '\0';
        while (blen > 0 && base[blen - 1] == '/') {
            base[--blen] = '\0';
        }
        int un = snprintf(url, sizeof(url), "%s/%s", base, path);
        if (un <= 0 || un >= (int)sizeof(url)) {
            ESP_LOGW(TAG, "HA binary URL truncated for path %s", path);
            return false;
        }
    }

    char auth[288];
    build_auth_header(token, auth, sizeof(auth));
    bool is_https = (strncasecmp(url, "https", 5) == 0);

    http_fetch_binary_opts_t opts = {
        .timeout_ms = HA_HTTP_TIMEOUT_MS,
        .use_tls_bundle = is_https,
        .max_redirects = 3,
        .max_size = HA_CAMERA_MAX_BYTES,
        .oversize = HTTP_BIN_OVERSIZE_REJECT,
        /* Never leak the HA bearer token to an absolute third-party URL. */
        .extra_header = (!absolute && auth[0] != '\0') ? auth : NULL,
        .label = "HA image",
    };

    esp_err_t err = http_fetch_binary(url, &opts, out_buf, out_len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HA image fetch failed for %s: %s", path, esp_err_to_name(err));
        return false;
    }
    return true;
}

// =============================================================================
// Public one-shot fetchers
// =============================================================================

cJSON *ha_client_fetch_entity(const char *base_url, const char *token,
                              const char *entity_id) {
    return fetch_entity_core(base_url, token, entity_id, NULL);
}

int ha_client_fetch_entity_states(const char *base_url, const char *token,
                                  const char *const *entity_ids, int count,
                                  ha_entity_state_t *out) {
    if (!base_url || base_url[0] == '\0' || !entity_ids || !out || count <= 0) {
        return 0;
    }
    if (count > 8) count = 8;
    memset(out, 0, sizeof(*out) * (size_t)count);

    http_fetch_conn_t *conn = http_fetch_conn_create();
    if (!conn) return 0;

    int ok_count = 0;
    for (int i = 0; i < count; i++) {
        const char *id = entity_ids[i];
        if (!id || id[0] == '\0') continue;

        char path[192];
        int pn = snprintf(path, sizeof(path), "api/states/%s", id);
        if (pn <= 0 || pn >= (int)sizeof(path)) continue;

        int status = 0;
        cJSON *json = fetch_path_core(base_url, token, path, conn, &status);
        if (json) {
            cJSON *st = cJSON_GetObjectItem(json, "state");
            if (cJSON_IsString(st) && st->valuestring) {
                strlcpy(out[i].state, st->valuestring, sizeof(out[i].state));
                out[i].ok = true;
                ok_count++;
            }
            cJSON_Delete(json);
        }

        /* No response at all (DNS/connect/TLS) or auth rejected: the rest of
         * the batch would just repeat the same failure. A 404 (entity renamed
         * or deleted) is isolated and the next entity is still tried. */
        if (status == 0 || status == 401 || status == 403) break;
    }

    http_fetch_conn_destroy(conn);
    return ok_count;
}

cJSON *ha_client_fetch_states(const char *base_url, const char *token) {
    if (!base_url || base_url[0] == '\0') {
        return NULL;
    }

    char base[288];
    size_t blen = strnlen(base_url, sizeof(base) - 1);
    if (blen >= sizeof(base)) blen = sizeof(base) - 1;
    memcpy(base, base_url, blen);
    base[blen] = '\0';
    while (blen > 0 && base[blen - 1] == '/') base[--blen] = '\0';

    char url[512];
    int un = snprintf(url, sizeof(url), "%s/api/states", base);
    if (un <= 0 || un >= (int)sizeof(url)) {
        return NULL;
    }

    char auth[288];
    build_auth_header(token, auth, sizeof(auth));
    bool is_https = (strncasecmp(url, "https", 5) == 0);

    http_fetch_opts_t opts = {
        .timeout_ms = HA_HTTP_TIMEOUT_MS,
        .use_tls_bundle = is_https,
        .max_redirects = 3,
        .max_attempts = 1,
        .max_response_bytes = HA_STATES_BUF_SIZE,
        .extra_header = (auth[0] != '\0') ? auth : NULL,
    };

    char *buffer = NULL;
    size_t total_read = 0;
    esp_err_t err = http_fetch_text(url, &opts, &buffer, &total_read);
    if (err != ESP_OK || total_read == 0) {
        if (buffer) heap_caps_free(buffer);
        ESP_LOGW(TAG, "HA /api/states fetch failed: %s", esp_err_to_name(err));
        return NULL;
    }
    cJSON *json = cJSON_Parse(buffer);
    heap_caps_free(buffer);
    if (!json || !cJSON_IsArray(json)) {
        if (json) cJSON_Delete(json);
        return NULL;
    }
    return json;
}

int ha_client_fetch_config(const char *base_url, const char *token,
                           cJSON **out_json) {
    if (out_json) {
        *out_json = NULL;
    }
    int status = 0;
    cJSON *json = fetch_path_core(base_url, token, "api/config", NULL, &status);
    if (json) {
        if (out_json) {
            *out_json = json;
        } else {
            cJSON_Delete(json);
        }
    }
    return status;
}

// =============================================================================
// Poll -- parse layout, fetch unique entities, project each tile
// =============================================================================

void ha_client_poll(const char *base_url, const char *token,
                    const char *tiles_config_json, ha_data_t *data) {
    if (!data) {
        return;
    }

    ha_dashboard_t layout;
    int count = get_layout(tiles_config_json, &layout);
    if (count > HA_DASH_MAX_TILES) {
        count = HA_DASH_MAX_TILES;
        layout.count = count;
    }

    if (!base_url || base_url[0] == '\0') {
        /* No server configured: publish the layout so the page can show its
         * "Not Connected" overlay with the right tile count. */
        if (ha_client_lock(data, 100)) {
            data->layout = layout;
            data->tile_count = count;
            data->connected = false;
            data->fail_count = 0;
            data->layout_gen++;
            ha_client_unlock(data);
        }
        return;
    }

    if (count <= 0) {
        /* No tiles configured -- publish a clean healthy zero-tile state so the
         * page shows "No Tiles Configured" rather than "Connecting...". */
        if (ha_client_lock(data, 100)) {
            data->layout = layout;
            data->tile_count = 0;
            data->connected = true;
            data->ever_ok = true;
            data->fail_count = 0;
            data->last_poll_ms = esp_timer_get_time() / 1000;
            data->layout_gen++;
            ha_client_unlock(data);
        }
        return;
    }

    /* The conn slot is owned for the whole fetch loop: set_page_active()
     * try-takes this mutex to destroy it, and must never win mid-fetch. */
    if (s_conn_mux) {
        xSemaphoreTake(s_conn_mux, portMAX_DELAY);
    }
    if (!s_conn) {
        s_conn = http_fetch_conn_create();
        if (!s_conn) {
            ESP_LOGW(TAG, "Failed to allocate HA keep-alive connection slot");
        }
    }

    /* De-dupe unique entity_ids (O(n^2), n<=HA_DASH_MAX_TILES). Each unique
     * entity is fetched ONCE, sequentially, reusing s_conn. */
    char   unique_ids[HA_DASH_MAX_TILES][HA_ENTITY_ID_LEN];
    cJSON *unique_json[HA_DASH_MAX_TILES];
    int    unique_count = 0;
    int    fetched_ok = 0;
    for (int i = 0; i < HA_DASH_MAX_TILES; i++) {
        unique_json[i] = NULL;
    }

    for (int i = 0; i < count; i++) {
        const char *ent = layout.tiles[i].entity_id;
        if (!ent || ent[0] == '\0') {
            continue;
        }
        if (strlen(ent) >= HA_ENTITY_ID_LEN) {
            ESP_LOGW(TAG, "HA entity id too long, skipping: %s", ent);
            continue;
        }
        bool seen = false;
        for (int u = 0; u < unique_count; u++) {
            if (strcmp(unique_ids[u], ent) == 0) {
                seen = true;
                break;
            }
        }
        if (seen) {
            continue;
        }
        snprintf(unique_ids[unique_count], HA_ENTITY_ID_LEN, "%s", ent);
        cJSON *ej = fetch_entity_core(base_url, token, ent, s_conn);
        unique_json[unique_count] = ej;
        if (ej) {
            fetched_ok++;
        }
        unique_count++;
    }

    /* Local Spotify-capable players for the rich media card's device sheet.
     * On demand only (one small POST on the shared keep-alive slot); a failure
     * still counts as a completed attempt so the UI stops "searching". */
    bool local_attempt = false;
    int  local_count = 0;
    ha_local_media_t local_media[HA_LOCAL_MEDIA_MAX];
    memset(local_media, 0, sizeof(local_media));
    if (s_local_media_request) {
        s_local_media_request = false;
        local_attempt = true;
        char *text = fetch_template_core(base_url, token, s_conn,
                                         HA_LOCAL_MEDIA_TEMPLATE);
        if (text) {
            local_count = ha_local_media_parse(text, local_media,
                                               HA_LOCAL_MEDIA_MAX);
            heap_caps_free(text);
            ESP_LOGI(TAG, "HA local media: %d device(s)", local_count);
        }
        /* Publish the lock-free mirror even if the data-lock publish below is
         * skipped, so the Spotify page always learns the outcome. */
        s_local_pub_count = 0;
        __sync_synchronize();
        if (local_count > 0) {
            memcpy(s_local_pub, local_media,
                   sizeof(ha_local_media_t) * (size_t)local_count);
        }
        __sync_synchronize();
        s_local_pub_count = (uint8_t)local_count;
        s_local_pub_gen++;
    }

    /* Automatic-brightness light sensor: one tiny fetch on the shared slot. */
    if (s_watch_request) {
        s_watch_request = false;
        char watch_entity[HA_WATCH_ENTITY_LEN];
        portENTER_CRITICAL(&s_watch_mux);
        snprintf(watch_entity, sizeof(watch_entity), "%s", s_watch_entity);
        portEXIT_CRITICAL(&s_watch_mux);

        if (watch_entity[0] != '\0') {
            cJSON *ej = fetch_entity_core(base_url, token, watch_entity, s_conn);
            float lux = 0.0f;
            bool valid = false;
            if (ej) {
                const cJSON *st = cJSON_GetObjectItemCaseSensitive(ej, "state");
                if (cJSON_IsString(st) && st->valuestring) {
                    char *end = NULL;
                    float v = strtof(st->valuestring, &end);
                    while (end && (*end == ' ' || *end == '\t')) end++;
                    if (end && end != st->valuestring && *end == '\0' &&
                        isfinite(v)) {
                        lux = v;
                        valid = true;
                    }
                }
                cJSON_Delete(ej);
            }
            portENTER_CRITICAL(&s_watch_mux);
            s_watch_lux = lux;
            s_watch_valid = valid;
            s_watch_ms = esp_timer_get_time() / 1000;
            portEXIT_CRITICAL(&s_watch_mux);
            ESP_LOGD(TAG, "HA watch %s: %.1f lux (valid=%d)",
                     watch_entity, lux, (int)valid);
        }
    }

    conn_teardown_if_page_left();
    if (s_conn_mux) {
        xSemaphoreGive(s_conn_mux);
    }

    /* Project every tile into local scratch. The views carry the rich media
     * fields (artist/art URL/position), so the 12-tile array is several KB --
     * keep it off the HA task stack, which also runs the TLS handshake. */
    if (!s_view_scratch) {
        s_view_scratch = heap_caps_calloc(
            HA_DASH_MAX_TILES, sizeof(ha_entity_view_t),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    ha_entity_view_t *local_views = s_view_scratch;
    if (!local_views) {
        for (int u = 0; u < unique_count; u++) {
            if (unique_json[u]) cJSON_Delete(unique_json[u]);
        }
        ESP_LOGW(TAG, "HA: no memory for entity view scratch");
        return;
    }
    bool local_valid[HA_DASH_MAX_TILES];
    for (int i = 0; i < count; i++) {
        cJSON *ej = NULL;
        const char *ent = layout.tiles[i].entity_id;
        if (ent && ent[0]) {
            for (int u = 0; u < unique_count; u++) {
                if (strcmp(unique_ids[u], ent) == 0) {
                    ej = unique_json[u];
                    break;
                }
            }
        }
        ha_domain_apply_entity(&layout.tiles[i], ej, &local_views[i]);
        local_valid[i] = (ej != NULL);
    }

    for (int u = 0; u < unique_count; u++) {
        if (unique_json[u]) {
            cJSON_Delete(unique_json[u]);
        }
    }

    /* Publish under the mutex. A wholly failed poll keeps the last good views
     * so the page can render them dimmed (PAGE_CONN_STALE) until the DOWN
     * threshold; the layout is always refreshed so a builder edit applies even
     * while offline. */
    if (ha_client_lock(data, 200)) {
        data->layout = layout;
        data->tile_count = count;
        data->layout_gen++;
        data->last_poll_ms = esp_timer_get_time() / 1000;
        if (local_attempt) {
            memcpy(data->local_media, local_media, sizeof(local_media));
            data->local_media_count = (uint8_t)local_count;
            data->local_media_loaded = true;
            data->local_media_gen++;
        }
        if (fetched_ok > 0) {
            data->connected = true;
            data->ever_ok = true;
            data->fail_count = 0;
            memcpy(data->views, local_views,
                   (size_t)HA_DASH_MAX_TILES * sizeof(ha_entity_view_t));
            memcpy(data->view_valid, local_valid, sizeof(local_valid));
        } else {
            data->connected = false;
            if (data->fail_count < UINT16_MAX) {
                data->fail_count++;
            }
        }
        ha_client_unlock(data);
        ESP_LOGD(TAG, "HA poll: %d tiles, %d/%d entities OK",
                 count, fetched_ok, unique_count);
    } else {
        ESP_LOGW(TAG, "HA: failed to acquire mutex for data update");
    }
}

// =============================================================================
// Service calls
// =============================================================================

void ha_client_request_service(const ha_service_call_t *call) {
    if (!call || !s_service_q) {
        return;
    }
    if (xQueueSend(s_service_q, call, 0) != pdTRUE) {
        ESP_LOGW(TAG, "HA service queue full; dropping %s.%s for %s",
                 call->domain, call->service, call->entity_id);
    }
}

void ha_client_request_local_media(void) {
    s_local_media_request = true;
}

int ha_client_copy_local_media(ha_local_media_t *out, int max_count) {
    if (!out || max_count <= 0) {
        return 0;
    }
    uint32_t gen = s_local_pub_gen;
    int n = s_local_pub_count;
    if (n > max_count) {
        n = max_count;
    }
    if (n > 0) {
        memcpy(out, s_local_pub, sizeof(ha_local_media_t) * (size_t)n);
    }
    __sync_synchronize();
    if (gen != s_local_pub_gen) {
        return -1;  /* a publish raced the copy; retry on the next tick */
    }
    return n;
}

uint32_t ha_client_local_media_gen(void) {
    return s_local_pub_gen;
}

void ha_client_set_watch_entity(const char *entity_id) {
    portENTER_CRITICAL(&s_watch_mux);
    snprintf(s_watch_entity, sizeof(s_watch_entity), "%s",
             entity_id ? entity_id : "");
    s_watch_lux = 0.0f;
    s_watch_ms = 0;
    s_watch_valid = false;
    portEXIT_CRITICAL(&s_watch_mux);
    s_watch_request = (entity_id && entity_id[0]);
}

void ha_client_request_watch(void) {
    portENTER_CRITICAL(&s_watch_mux);
    bool have = s_watch_entity[0] != '\0';
    portEXIT_CRITICAL(&s_watch_mux);
    if (have) {
        s_watch_request = true;
    }
}

void ha_client_get_watch(float *lux, int64_t *sample_ms, bool *valid) {
    portENTER_CRITICAL(&s_watch_mux);
    if (lux) *lux = s_watch_lux;
    if (sample_ms) *sample_ms = s_watch_ms;
    if (valid) *valid = s_watch_valid;
    portEXIT_CRITICAL(&s_watch_mux);
}

static bool call_service_core(const char *base_url, const char *token,
                              const ha_service_call_t *call) {
    if (!base_url || base_url[0] == '\0' || !call ||
        call->domain[0] == '\0' || call->service[0] == '\0') {
        return false;
    }

    cJSON *body = cJSON_CreateObject();
    if (!body) {
        return false;
    }
    if (call->entity_id[0]) {
        cJSON_AddStringToObject(body, "entity_id", call->entity_id);
    }
    if (call->has_brightness) {
        cJSON_AddNumberToObject(body, "brightness", call->brightness);
    }
    if (call->has_temperature) {
        cJSON_AddNumberToObject(body, "temperature", call->temperature);
    }
    if (call->has_percentage) {
        cJSON_AddNumberToObject(body, "percentage", call->percentage);
    }
    if (call->has_hvac_mode && call->hvac_mode[0]) {
        cJSON_AddStringToObject(body, "hvac_mode", call->hvac_mode);
    }
    if (call->has_position) {
        cJSON_AddNumberToObject(body, "position", call->position);
    }
    if (call->has_source && call->source[0]) {
        cJSON_AddStringToObject(body, "source", call->source);
    }
    if (call->has_media && call->media_content_type[0]) {
        cJSON_AddStringToObject(body, "media_content_type", call->media_content_type);
        cJSON_AddStringToObject(body, "media_content_id", call->media_content_id);
    }

    char payload[512];
    bool ok = cJSON_PrintPreallocated(body, payload, sizeof(payload), 0);
    cJSON_Delete(body);
    if (!ok) {
        ESP_LOGW(TAG, "HA service payload too large");
        return false;
    }

    char base[288];
    size_t blen = strnlen(base_url, sizeof(base) - 1);
    if (blen >= sizeof(base)) blen = sizeof(base) - 1;
    memcpy(base, base_url, blen);
    base[blen] = '\0';
    while (blen > 0 && base[blen - 1] == '/') base[--blen] = '\0';

    char url[640];
    int un = snprintf(url, sizeof(url), "%s/api/services/%s/%s",
                      base, call->domain, call->service);
    if (un <= 0 || un >= (int)sizeof(url)) {
        return false;
    }

    char auth[288];
    build_auth_header(token, auth, sizeof(auth));
    bool is_https = (strncasecmp(url, "https", 5) == 0);

    http_fetch_opts_t opts = {
        .timeout_ms = HA_HTTP_TIMEOUT_MS,
        .use_tls_bundle = is_https,
        .max_redirects = 0,
        .max_attempts = 1,
        .max_response_bytes = 8192,
        .extra_header = (auth[0] != '\0') ? auth : NULL,
        .post_body = payload,
        .content_type = "application/json",
    };

    char *resp = NULL;
    size_t resp_len = 0;
    int status = 0;
    opts.status_out = &status;
    esp_err_t err = http_fetch_text(url, &opts, &resp, &resp_len);
    if (resp) heap_caps_free(resp);
    if (err != ESP_OK || status < 200 || status >= 300) {
        ESP_LOGW(TAG, "HA service %s.%s failed (status %d): %s",
                 call->domain, call->service, status, esp_err_to_name(err));
        return false;
    }
    return true;
}

int ha_client_process_pending(const char *base_url, const char *token) {
    if (!s_service_q) {
        return 0;
    }
    int sent = 0;
    ha_service_call_t call;
    while (xQueueReceive(s_service_q, &call, 0) == pdTRUE) {
        if (call_service_core(base_url, token, &call)) {
            sent++;
        }
    }
    return sent;
}

// =============================================================================
// Camera snapshots
// =============================================================================

void ha_client_poll_cameras(const char *base_url, const char *token,
                            ha_data_t *data, int visible_page,
                            ha_camera_offer_cb offer,
                            void *ctx) {
    if (!data || !offer || !base_url || base_url[0] == '\0') {
        return;
    }

    ha_dashboard_t layout;
    int count = 0;
    if (ha_client_lock(data, 100)) {
        layout = data->layout;
        count = data->tile_count;
        ha_client_unlock(data);
    } else {
        return;
    }
    if (count > HA_DASH_MAX_TILES) count = HA_DASH_MAX_TILES;

    for (int i = 0; i < count; i++) {
        const ha_tile_cfg_t *t = &layout.tiles[i];
        if (t->page != visible_page) continue;
        if (t->domain != HA_DOMAIN_CAMERA && t->domain != HA_DOMAIN_IMAGE) {
            continue;
        }
        if (t->entity_id[0] == '\0') {
            continue;
        }
        /* Camera entities are served from /api/camera_proxy, image entities
         * from /api/image_proxy. Both return a JPEG; HA redirects to a signed
         * URL, which fetch_binary_core follows. */
        const char *proxy = (t->domain == HA_DOMAIN_CAMERA) ? "camera_proxy"
                                                             : "image_proxy";
        char path[192];
        int pn = snprintf(path, sizeof(path), "api/%s/%s", proxy, t->entity_id);
        if (pn <= 0 || pn >= (int)sizeof(path)) {
            continue;
        }
        uint8_t *jpg = NULL;
        size_t len = 0;
        if (fetch_binary_core(base_url, token, path, &jpg, &len) && jpg && len) {
            offer(t->entity_id, jpg, len, ctx);
            heap_caps_free(jpg);
        }
    }
}

// =============================================================================
// Media player album artwork
// =============================================================================

static uint32_t media_art_hash(uint32_t h, const char *s, bool stop_at_query) {
    for (const char *p = s ? s : ""; *p; p++) {
        if (stop_at_query && *p == '?') break;
        h ^= (uint8_t)*p;
        h *= 16777619u;
    }
    /* Separator so "ab"+"c" cannot collide with "a"+"bc". */
    h ^= 0xffu;
    h *= 16777619u;
    return h;
}

/** Change key for a track's artwork. HA re-signs entity_picture on every state
 *  write (and rotates its proxy `cache` token), so hashing the URL would
 *  re-download the same cover every poll. The title+artist identify the track;
 *  the query-less proxy path identifies the entity. */
static uint32_t media_art_key(const char *title, const char *artist,
                              const char *picture) {
    uint32_t h = 2166136261u;
    h = media_art_hash(h, title, false);
    h = media_art_hash(h, artist, false);
    h = media_art_hash(h, picture, true);
    return h ? h : 1u;
}

void ha_client_poll_media_art(const char *base_url, const char *token,
                              ha_data_t *data, int visible_page,
                              ha_media_art_offer_cb offer, void *ctx) {
    if (!data || !offer || !base_url || base_url[0] == '\0') {
        return;
    }

    ha_dashboard_t layout;
    bool available[HA_DASH_MAX_TILES];
    uint32_t keys[HA_DASH_MAX_TILES];
    char *pictures = NULL;
    int count = 0;

    if (ha_client_lock(data, 100)) {
        layout = data->layout;
        count = data->tile_count;
        if (count > HA_DASH_MAX_TILES) count = HA_DASH_MAX_TILES;
        int wanted = 0;
        for (int i = 0; i < count; i++) {
            available[i] = data->view_valid[i] && data->views[i].available;
            keys[i] = media_art_key(data->views[i].secondary,
                                    data->views[i].media_artist,
                                    data->views[i].media_picture);
            if (layout.tiles[i].page == visible_page &&
                layout.tiles[i].domain == HA_DOMAIN_MEDIA_PLAYER &&
                available[i] && data->views[i].media_picture[0]) {
                wanted++;
            }
        }
        /* No visible player with artwork: skip the per-poll copy entirely. */
        if (wanted == 0) {
            ha_client_unlock(data);
            return;
        }
        /* Copy only the artwork URLs into the persistent PSRAM scratch: the HA
         * poll task also runs the software JPEG decoder and must keep its
         * stack headroom. */
        size_t plen = sizeof(((ha_entity_view_t *)0)->media_picture);
        if (!s_art_scratch) {
            s_art_scratch = heap_caps_calloc(
                HA_DASH_MAX_TILES, plen,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        char *pics = s_art_scratch;
        if (pics) {
            for (int i = 0; i < count; i++) {
                snprintf(pics + i * plen, plen, "%s",
                         data->views[i].media_picture);
            }
        }
        ha_client_unlock(data);
        if (!pics) return;
        pictures = pics;
    } else {
        return;
    }

    size_t pic_len = sizeof(((ha_entity_view_t *)0)->media_picture);
    bool offered[HA_DASH_MAX_TILES] = {false};
    for (int i = 0; i < count; i++) {
        const ha_tile_cfg_t *t = &layout.tiles[i];
        if (t->page != visible_page) continue;
        if (t->domain != HA_DOMAIN_MEDIA_PLAYER) continue;
        const char *picture = pictures + (size_t)i * pic_len;
        if (t->entity_id[0] == '\0' || !available[i] || picture[0] == '\0') {
            continue;
        }

        uint32_t key = keys[i];
        if (s_media_art_key[i] == key) {
            continue;
        }
        int64_t now_ms = esp_timer_get_time() / 1000;
        if (s_media_art_fail_ms[i] &&
            now_ms - s_media_art_fail_ms[i] < MEDIA_ART_RETRY_MS) {
            continue;
        }

        /* A layout may place the same entity on two cards. The offer applies
         * the decoded cover to every visible card for the entity, so a second
         * download for the duplicate is wasted. */
        bool dup = false;
        for (int j = 0; j < i; j++) {
            if (offered[j] &&
                strcmp(layout.tiles[j].entity_id, t->entity_id) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            s_media_art_key[i] = key;
            continue;
        }

        const char *path = picture;
        while (*path == '/') path++;

        uint8_t *jpg = NULL;
        size_t len = 0;
        if (fetch_binary_core(base_url, token, path, &jpg, &len) && jpg && len) {
            bool applied = offer(t->entity_id, jpg, len, ctx);
            heap_caps_free(jpg);
            offered[i] = applied;
            /* Cache only a cover that actually reached a tile; a decode or
             * lookup failure retries next poll. */
            s_media_art_key[i] = applied ? key : 0;
            s_media_art_fail_ms[i] = applied ? 0 : (now_ms ? now_ms : 1);
        } else {
            /* Retry after the backoff instead of caching a failed fetch. */
            s_media_art_key[i] = 0;
            s_media_art_fail_ms[i] = now_ms ? now_ms : 1;
        }
    }

}
