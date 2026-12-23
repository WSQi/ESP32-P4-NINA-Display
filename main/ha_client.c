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
#include "esp_attr.h"      /* EXT_RAM_BSS_ATTR: keep poll scratch in PSRAM */
#include "cJSON.h"
#include <string.h>
#include <strings.h>   /* strncasecmp / strcasecmp */
#include <stdlib.h>
#include <math.h>
#include <stdatomic.h>
#include <time.h>

static const char *TAG = "ha_client";

/* Maximum response size (PSRAM), protective cap. A single HA entity is tiny
 * (~0.5-2.6 KB), but keep JSON's protective cap: a response over this is
 * truncated -> parse fails -> the tile shows unresolved rather than OOM. */
#define HA_RESPONSE_BUF_SIZE   262144

/* Full /api/states dump for the builder dropdown (can be several hundred KB on
 * a busy install). */
#define HA_STATES_BUF_SIZE     1048576

/* HTTP timeout for HA state requests */
#define HA_HTTP_TIMEOUT_MS     5000
/* Hard wall-clock budget for one poll cycle. A failed HA host must not turn
 * N sequential entity requests into minutes of task time. */
#define HA_POLL_BUDGET_US      (8LL * 1000000LL)

/* Longest entity_id we store per de-dupe slot. */
#define HA_ENTITY_ID_LEN       128

/* Camera snapshot cap: a 720p JPEG is well under 1 MB; reject anything larger
 * rather than allocate unbounded PSRAM. */
#define HA_CAMERA_MAX_BYTES    (2u * 1024u * 1024u)

/* Service queue depth. A tap that cannot enqueue is dropped with a warning. */
#define HA_SERVICE_QUEUE_LEN   8

/* Cached parsed layout + its source string -- avoids re-parsing and re-walking
 * the layout on every poll cycle. */
static EXT_RAM_BSS_ATTR ha_dashboard_t s_cached_layout;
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
                                const char *entity_id, http_fetch_conn_t *conn,
                                int *status_out);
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

/* Home-wide notifications + running timers for the HA head bar / Status card.
 * Emitted as JSON; fetch_template_core() escapes it into the request body. */
#define HA_STATUS_TEMPLATE \
    "{% set notes = states.persistent_notification | list %}" \
    "{% set timers = states.timer | selectattr('state','in',['active','paused']) | list %}" \
    "{\"notes\":[{% for x in notes[:4] %}" \
    "{\"title\":{{ (x.attributes.title or x.name)|tojson }}," \
    "\"message\":{{ (x.attributes.message or '')|tojson }}}" \
    "{% if not loop.last %},{% endif %}{% endfor %}]," \
    "\"timers\":[{% for x in timers[:4] %}" \
    "{\"name\":{{ x.name|tojson }}, \"state\":{{ x.state|tojson }}," \
    "\"finishes\":{{ (x.attributes.finishes_at or '')|tojson }}," \
    "\"entity_id\":{{ x.entity_id|tojson }}}" \
    "{% if not loop.last %},{% endif %}{% endfor %}]}"

/* Slow support polls (history / calendar / status) cadence. Entity states
 * still follow the configured poll interval; rich data refreshes sparingly to
 * protect the single TLS connection and the HA server. */
#define HA_SUPPORT_POLL_MS 60000
#define HA_POLL_MAX_ENTITIES 48
static int64_t s_last_support_ms = 0;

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
    s_last_support_ms = 0;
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

    /* ha_dashboard_t is ~7.6 KB; keep the parse scratch off the poll stack. */
    static EXT_RAM_BSS_ATTR ha_dashboard_t parsed;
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
                                const char *entity_id, http_fetch_conn_t *conn,
                                int *status_out) {
    if (!entity_id || entity_id[0] == '\0') {
        return NULL;
    }
    char path[192];
    int pn = snprintf(path, sizeof(path), "api/states/%s", entity_id);
    if (pn <= 0 || pn >= (int)sizeof(path)) {
        ESP_LOGW(TAG, "HA entity path truncated: %s", entity_id);
        return NULL;
    }
    return fetch_path_core(base_url, token, path, conn, status_out);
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

    /* JSON-escape the template (quotes, backslashes, control chars). */
    char esc[1800];
    size_t ei = 0;
    for (size_t i = 0; template_text[i] && ei + 7 < sizeof(esc); i++) {
        unsigned char c = (unsigned char)template_text[i];
        if (c == '"' || c == '\\') {
            esc[ei++] = '\\'; esc[ei++] = (char)c;
        } else if (c == '\n') {
            esc[ei++] = '\\'; esc[ei++] = 'n';
        } else if (c == '\r') {
            esc[ei++] = '\\'; esc[ei++] = 'r';
        } else if (c == '\t') {
            esc[ei++] = '\\'; esc[ei++] = 't';
        } else if (c < 0x20) {
            ei += (size_t)snprintf(esc + ei, sizeof(esc) - ei, "\\u%04x", c);
        } else {
            esc[ei++] = (char)c;
        }
    }
    esc[ei] = '\0';

    char body[2048];
    int bn = snprintf(body, sizeof(body), "{\"template\":\"%s\"}", esc);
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
    return fetch_entity_core(base_url, token, entity_id, NULL, NULL);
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

static void add_unique_entity(const char *ent,
                              char unique_ids[HA_POLL_MAX_ENTITIES][HA_ENTITY_ID_LEN],
                              int *unique_count)
{
    if (!ent || !ent[0] || strlen(ent) >= HA_ENTITY_ID_LEN) return;
    if (*unique_count >= HA_POLL_MAX_ENTITIES) return;
    for (int u = 0; u < *unique_count; u++) {
        if (strcmp(unique_ids[u], ent) == 0) return;
    }
    snprintf(unique_ids[*unique_count], HA_ENTITY_ID_LEN, "%s", ent);
    (*unique_count)++;
}

static cJSON *find_unique_json(const char *ent,
                               char unique_ids[HA_POLL_MAX_ENTITIES][HA_ENTITY_ID_LEN],
                               cJSON *unique_json[HA_POLL_MAX_ENTITIES], int unique_count)
{
    if (!ent || !ent[0]) return NULL;
    for (int u = 0; u < unique_count; u++) {
        if (strcmp(unique_ids[u], ent) == 0) return unique_json[u];
    }
    return NULL;
}

static void iso_utc(int64_t offset_s, char *out, size_t out_len)
{
    time_t t = time(NULL) + (time_t)offset_s;
    struct tm tmv;
    gmtime_r(&t, &tmv);
    strftime(out, out_len, "%Y-%m-%dT%H:%M:%SZ", &tmv);
}

void ha_client_poll(const char *base_url, const char *token,
                    const char *tiles_config_json, ha_data_t *data) {
    if (!data) {
        return;
    }

    static EXT_RAM_BSS_ATTR ha_dashboard_t layout;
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

    /* De-dupe unique entity_ids (primary + power_flow aux entities). Each
     * unique entity is fetched ONCE, sequentially, reusing s_conn. */
    /* Poll-task static scratch: this task also runs TLS handshakes and JPEG
     * fallback decodes, so the entity/history/status buffers stay off its
     * small stack. Only ha_poll_task ever calls ha_client_poll(). */
    static EXT_RAM_BSS_ATTR char   unique_ids[HA_POLL_MAX_ENTITIES][HA_ENTITY_ID_LEN];
    static EXT_RAM_BSS_ATTR cJSON *unique_json[HA_POLL_MAX_ENTITIES];
    int    unique_count = 0;
    int    fetched_ok = 0;
    for (int i = 0; i < HA_POLL_MAX_ENTITIES; i++) {
        unique_json[i] = NULL;
    }

    for (int i = 0; i < count; i++) {
        add_unique_entity(layout.tiles[i].entity_id, unique_ids, &unique_count);
        if (layout.tiles[i].domain == HA_DOMAIN_POWER_FLOW) {
            for (int a = 0; a < 3; a++) {
                add_unique_entity(layout.tiles[i].aux[a], unique_ids, &unique_count);
            }
        }
    }

    const int64_t poll_start_us = esp_timer_get_time();
    int consecutive_transport_fail = 0;
    for (int u = 0; u < unique_count; u++) {
        if (esp_timer_get_time() - poll_start_us > HA_POLL_BUDGET_US) {
            ESP_LOGW(TAG, "HA poll: entity budget exceeded at %d/%d", u, unique_count);
            break;
        }
        int ent_status = 0;
        cJSON *ej = fetch_entity_core(base_url, token, unique_ids[u], s_conn, &ent_status);
        unique_json[u] = ej;
        if (ej) {
            fetched_ok++;
            consecutive_transport_fail = 0;
        } else if (ent_status == 0 || ent_status == 401 || ent_status == 403) {
            /* Connection/auth failure would repeat identically for every
             * remaining entity; stop after two so one poll cannot stall for
             * N * timeout. */
            if (++consecutive_transport_fail >= 2) {
                ESP_LOGW(TAG, "HA poll: transport failure, skipping %d remaining entities",
                         unique_count - u - 1);
                break;
            }
        }
    }

    /* Rich support polls (history / calendar / status). Throttled; skipped if
     * the entity fetch already showed the host is unreachable. */
    bool support_due = false;
    int64_t now_ms = esp_timer_get_time() / 1000;
    bool transport_dead = (unique_count > 0 && fetched_ok == 0);
    if (!transport_dead &&
        (s_last_support_ms == 0 || now_ms - s_last_support_ms >= HA_SUPPORT_POLL_MS)) {
        support_due = true;
    }
    bool support_ok = true;
    static EXT_RAM_BSS_ATTR float   hist_vals[HA_DASH_MAX_TILES][HA_VIEW_HISTORY_POINTS];
    static EXT_RAM_BSS_ATTR uint8_t hist_count[HA_DASH_MAX_TILES];
    static EXT_RAM_BSS_ATTR bool    hist_binary[HA_DASH_MAX_TILES];
    memset(hist_count, 0, sizeof(hist_count));
    memset(hist_binary, 0, sizeof(hist_binary));

    /* Per-tile calendar/status payloads are parsed after the connection is
     * released, into the same local_views array used for entity projection. */
    static EXT_RAM_BSS_ATTR char *calendar_json[HA_DASH_MAX_TILES];
    memset(calendar_json, 0, sizeof(calendar_json));
    static EXT_RAM_BSS_ATTR char status_buf[2048];
    status_buf[0] = '\0';
    bool status_fetched = false;

    if (support_due) {
        /* History for sensor / binary_sensor / energy tiles (one request per
         * unique entity, capped to keep the poll bounded). */
        static EXT_RAM_BSS_ATTR char hist_done[HA_POLL_MAX_ENTITIES][HA_ENTITY_ID_LEN];
        int  hist_done_count = 0;
        int  hist_requests = 0;
        char start_iso[32];
        iso_utc(-24 * 3600, start_iso, sizeof(start_iso));
        for (int i = 0; i < count && hist_requests < 8; i++) {
            if (esp_timer_get_time() - poll_start_us > HA_POLL_BUDGET_US) {
                support_ok = false;
                break;
            }
            const ha_tile_cfg_t *t = &layout.tiles[i];
            bool want_hist = (t->domain == HA_DOMAIN_SENSOR ||
                              t->domain == HA_DOMAIN_BINARY_SENSOR ||
                              t->domain == HA_DOMAIN_ENERGY ||
                              (t->domain == HA_DOMAIN_UNKNOWN && t->entity_id[0]));
            if (!want_hist || !t->entity_id[0]) continue;
            bool seen = false;
            for (int d = 0; d < hist_done_count; d++) {
                if (strcmp(hist_done[d], t->entity_id) == 0) { seen = true; break; }
            }
            if (seen) continue;
            if (hist_done_count < HA_POLL_MAX_ENTITIES) {
                snprintf(hist_done[hist_done_count++], HA_ENTITY_ID_LEN, "%s", t->entity_id);
            }
            char path[256];
            int pn = snprintf(path, sizeof(path),
                              "api/history/period/%s?filter_entity_id=%s&minimal_response&no_attributes",
                              start_iso, t->entity_id);
            if (pn <= 0 || pn >= (int)sizeof(path)) continue;
            hist_requests++;
            int hstatus = 0;
            cJSON *hj = fetch_path_core(base_url, token, path, s_conn, &hstatus);
            if (!hj) {
                ESP_LOGW(TAG, "history fetch failed for %s", t->entity_id);
                if (hstatus == 0 || hstatus == 401 || hstatus == 403) {
                    support_ok = false;
                    break;
                }
                continue;
            }
            char *hraw = cJSON_PrintUnformatted(hj);
            cJSON_Delete(hj);
            if (!hraw) continue;
            bool binary = (t->domain == HA_DOMAIN_BINARY_SENSOR);
            /* Apply to every tile sharing this entity. */
            for (int j = i; j < count; j++) {
                if (strcmp(layout.tiles[j].entity_id, t->entity_id) != 0) continue;
                float tmp[HA_VIEW_HISTORY_POINTS];
                bool jb = (layout.tiles[j].domain == HA_DOMAIN_BINARY_SENSOR);
                int hn = ha_history_parse(hraw, jb, tmp, HA_VIEW_HISTORY_POINTS);
                if (hn > 0) {
                    memcpy(hist_vals[j], tmp, (size_t)hn * sizeof(float));
                    hist_count[j] = (uint8_t)hn;
                    hist_binary[j] = jb;
                }
            }
            (void)binary;
            cJSON_free(hraw);
        }

        /* Calendar tiles: upcoming events for the next 7 days. */
        char cal_start[32], cal_end[32];
        iso_utc(0, cal_start, sizeof(cal_start));
        iso_utc(7 * 24 * 3600, cal_end, sizeof(cal_end));
        for (int i = 0; i < count && i < HA_DASH_MAX_TILES && support_ok; i++) {
            if (esp_timer_get_time() - poll_start_us > HA_POLL_BUDGET_US) {
                support_ok = false;
                break;
            }
            const ha_tile_cfg_t *t = &layout.tiles[i];
            if (t->domain != HA_DOMAIN_CALENDAR || !t->entity_id[0]) continue;
            char path[256];
            int pn = snprintf(path, sizeof(path),
                              "api/calendars/%s?start=%s&end=%s",
                              t->entity_id, cal_start, cal_end);
            if (pn <= 0 || pn >= (int)sizeof(path)) continue;
            int cstatus = 0;
            cJSON *cj = fetch_path_core(base_url, token, path, s_conn, &cstatus);
            if (!cj) {
                if (cstatus == 0 || cstatus == 401 || cstatus == 403) {
                    support_ok = false;
                    break;
                }
                continue;
            }
            calendar_json[i] = cJSON_PrintUnformatted(cj);
            cJSON_Delete(cj);
        }

        /* Status: persistent notifications + running timers. */
        if (support_ok && esp_timer_get_time() - poll_start_us <= HA_POLL_BUDGET_US) {
            char *st = fetch_template_core(base_url, token, s_conn, HA_STATUS_TEMPLATE);
            if (st) {
                snprintf(status_buf, sizeof(status_buf), "%s", st);
                status_fetched = true;
                heap_caps_free(st);
            }
        }
        /* Only advance the slow-poll clock when the pass wasn't cut short, so a
         * failed/over-budget pass retries on the next regular poll. */
        if (support_ok) s_last_support_ms = now_ms;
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
            cJSON *ej = fetch_entity_core(base_url, token, watch_entity, s_conn, NULL);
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
        cJSON *ej = find_unique_json(layout.tiles[i].entity_id,
                                     unique_ids, unique_json, unique_count);
        ha_domain_apply_entity(&layout.tiles[i], ej, &local_views[i]);
        local_valid[i] = (ej != NULL);

        if (layout.tiles[i].domain == HA_DOMAIN_POWER_FLOW) {
            for (int a = 0; a < 3; a++) {
                cJSON *aj = find_unique_json(layout.tiles[i].aux[a],
                                             unique_ids, unique_json, unique_count);
                if (!aj) continue;
                const cJSON *stj = cJSON_GetObjectItem(aj, "state");
                float av = 0.0f;
                if (cJSON_IsString(stj) && stj->valuestring &&
                    ha_state_to_number(stj->valuestring, &av)) {
                    local_views[i].aux_values[a] = av;
                    local_views[i].aux_valid[a] = true;
                }
            }
        }
        if (calendar_json[i]) {
            ha_calendar_parse(calendar_json[i], &local_views[i]);
            cJSON_free(calendar_json[i]);
            calendar_json[i] = NULL;
            local_valid[i] = true;
        }
        if (hist_count[i] > 0) {
            memcpy(local_views[i].history, hist_vals[i],
                   (size_t)hist_count[i] * sizeof(float));
            local_views[i].history_count = hist_count[i];
            local_views[i].history_binary = hist_binary[i];
            local_views[i].history_valid = true;
        }
    }

    for (int i = 0; i < HA_DASH_MAX_TILES; i++) {
        if (calendar_json[i]) {
            cJSON_free(calendar_json[i]);
            calendar_json[i] = NULL;
        }
    }
    for (int u = 0; u < unique_count; u++) {
        if (unique_json[u]) {
            cJSON_Delete(unique_json[u]);
        }
    }

    ha_status_t status_local;
    memset(&status_local, 0, sizeof(status_local));
    if (status_fetched) {
        ha_status_parse(status_buf, &status_local);
    }
    bool poll_healthy = (fetched_ok > 0 || unique_count == 0);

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
        if (status_fetched) {
            data->status = status_local;
            data->status_loaded = true;
            data->status_gen++;
        }
        if (poll_healthy) {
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
    if (call->has_humidity) {
        cJSON_AddNumberToObject(body, "humidity", call->humidity);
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
    if (call->has_value) {
        cJSON_AddNumberToObject(body, "value", call->value);
    }
    if (call->has_option && call->option[0]) {
        cJSON_AddStringToObject(body, "option", call->option);
    }
    if (call->has_volume_level) {
        cJSON_AddNumberToObject(body, "volume_level", call->volume_level);
    }
    if (call->has_tilt) {
        cJSON_AddNumberToObject(body, "tilt_position", call->tilt_position);
    }
    if (call->has_datetime) {
        if (call->dt_date[0]) cJSON_AddStringToObject(body, "date", call->dt_date);
        if (call->dt_time[0]) cJSON_AddStringToObject(body, "time", call->dt_time);
    }
    if (call->has_color_temp) {
        cJSON_AddNumberToObject(body, "color_temp_kelvin", call->color_temp_kelvin);
    }
    if (call->has_duration && call->duration[0]) {
        cJSON_AddStringToObject(body, "duration", call->duration);
    }

    char payload[768];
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

    static EXT_RAM_BSS_ATTR ha_dashboard_t layout;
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

    static EXT_RAM_BSS_ATTR ha_dashboard_t layout;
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
