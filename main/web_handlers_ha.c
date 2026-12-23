/**
 * @file web_handlers_ha.c
 * @brief HTTP handlers for the Home Assistant page.
 *
 * Four routes, all ROUTE_AUTH_REQUIRED (see web_server.c) and each also
 * REQUIRE_AUTH() first-line (defense-in-depth):
 *   GET  /api/ha-config  -- return the 5 Home Assistant config fields
 *   POST /api/ha-config  -- validate, snapshot+save, invalidate cache, live-apply
 *                           ("preview":true applies live WITHOUT persisting)
 *   GET  /api/ha-probe   -- one-shot fetch of ONE entity (GET {base}/api/states/
 *                           <entity_id>) with Bearer auth, forward the entity JSON
 *   GET  /api/ha-test    -- one-shot credentials check (GET {base}/api/config),
 *                           reports a coarse verdict instead of the raw body
 *
 * Mirrors web_handlers_json.c (config get/post + proxy). The HA page fetches
 * per-entity (GET /api/states/<entity_id>) rather than a single URL, so the
 * probe takes ?entity=<entity_id> and honors X-HA-BASE / X-HA-TOKEN override
 * headers so the config UI can probe before Save (mirrors X-JSON-URL /
 * X-JSON-AUTH in the JSON proxy). The ~6 KB tiles blob stays off the main
 * /api/config payload by using its own endpoints.
 */

#include "web_server_internal.h"
#include "ha_client.h"            /* ha_client_fetch_entity / ha_client_invalidate_config_cache */
#include "ha_dashboard.h"         /* ha_dashboard_parse (layout validation) */
#include "ui/nina_ha.h"           /* ha_page_refresh_config */
#include "ui/nina_dashboard.h"    /* nina_dashboard_set_ha_enabled */
#include "ui/nina_nav_arbiter.h"  /* nav_arbiter_notify_topology_changed */
#include "tasks.h"                /* ha_ensure_task_running */
#include "display_defs.h"         /* LVGL_LOCK_TIMEOUT_MS */
#include "bsp/esp-bsp.h"
#include "bsp/display.h"          /* bsp_display_lock / bsp_display_unlock */
#include "web_async.h"    /* offload blocking outbound fetches off httpd */
#include "esp_heap_caps.h"
#include "esp_attr.h"      /* EXT_RAM_BSS_ATTR: layout scratch in PSRAM */
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>
#include <strings.h>              /* strncasecmp */

/* POST body cap: the tiles blob is ha_tiles_config[6144]; JSON-escaped and
 * wrapped with base/token/interval fields it stays well under this. PSRAM-backed. */
#define HA_CONFIG_MAX_PAYLOAD  16384

/**
 * @brief Apply the current Home Assistant config to the live UI, without
 *        touching persistence.
 *
 * Shared spine for every path that changes HA page config: the POST handler
 * (save and preview) and the backup restore path. Reads the values it applies
 * from the live config (app_config_get / app_config_get_ha_tiles), so the caller
 * must have already committed them there via app_config_save(),
 * app_config_apply_preview(), or app_config_set_ha_tiles[_ram]().
 *
 * Steps, in order: drop the client's parsed-tiles cache so the next poll re-reads
 * the config; rebuild the page widget tree to the new rows/tiles; show/hide the
 * page per @p enabled; re-resolve navigation (the page just appeared/disappeared
 * from the arbiter ladder); start the poll task if the page is enabled.
 *
 * The refresh + enable calls touch LVGL and do NOT self-lock, so they run under
 * the display lock (matches json_page_refresh_config usage). A lock timeout is
 * not fatal -- the next poll picks the config up.
 */
void ha_page_apply_live(bool enabled)
{
    ha_client_invalidate_config_cache();
    if (bsp_display_lock(LVGL_LOCK_TIMEOUT_MS)) {
        ha_page_refresh_config();
        nina_dashboard_set_ha_enabled(enabled);
        bsp_display_unlock();
    } else {
        ESP_LOGW(TAG, "HA config: display lock timeout; page refresh deferred to next poll");
    }

    nav_arbiter_notify_topology_changed();

    /* A runtime enable must start the poll task without a reboot; idempotent
     * (no-op when disabled or already running). */
    if (enabled) {
        ha_ensure_task_running();
        /* Preview/save just rebuilt the page from RAM config; fetch now so the
         * new tiles get values instead of sitting at "--" until the interval. */
        ha_kick_poll();
    }
}

/**
 * @brief GET /api/ha-config  -- return the Home Assistant config fields.
 *
 * Mirrors json_config_get_handler. The token is redacted to the "********"
 * sentinel (same as GET /api/config); the UI round-trips the sentinel and the
 * POST handler below preserves the stored token when it sees it.
 */
esp_err_t ha_config_get_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    app_config_t *cfg = app_config_get();
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    cJSON_AddBoolToObject(root,   "ha_enabled",           cfg->ha_enabled);
    cJSON_AddStringToObject(root, "ha_base_url",           cfg->ha_base_url);
    cJSON_AddStringToObject(root, "ha_token",              cfg->ha_token[0] != '\0' ? "********" : "");
    cJSON_AddNumberToObject(root, "ha_update_interval_s",  cfg->ha_update_interval_s);
    cJSON_AddStringToObject(root, "ha_tiles_config",       app_config_get_ha_tiles());

    return send_json_response(req, root);
}

/**
 * @brief POST /api/ha-config  -- persist the Home Assistant config fields and
 *        apply them live.
 *
 * Snapshot+save pattern (project rule: never field-write the live &s_config):
 * heap-alloc a PSRAM copy of the config, set the 5 fields, app_config_save(),
 * then live-apply (invalidate the client's parsed-tiles cache + rebuild the
 * page widget tree + show/hide the page + start the poll task). app_config_t
 * is ~7.6 KB, so the copy lives in PSRAM -- never on the httpd stack (two
 * copies overflow it -> panic).
 *
 * Preview: a body carrying "preview":true runs the identical validation and
 * live-apply path but swaps both persist calls for their RAM-only twins --
 * app_config_apply_preview() instead of app_config_save(),
 * app_config_set_ha_tiles_ram() instead of app_config_set_ha_tiles(). Nothing
 * reaches NVS, so the panel shows the candidate config while the saved one is
 * untouched. The live-apply helpers read app_config_get() /
 * app_config_get_ha_tiles(), which is exactly what those two RAM-only writes
 * update, so preview needs no separate apply path. Neither RAM-only write
 * touches the unsaved-changes flag, so a preview never raises the web UI's
 * "unsaved changes" bar.
 */
esp_err_t ha_config_post_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *root = receive_json_body(req, HA_CONFIG_MAX_PAYLOAD);
    if (root == NULL) {
        return ESP_OK;  /* error response already sent */
    }

    /* Length guards: reject over-long strings up front so a truncated blob is
     * never silently persisted. sizeof() reads the field width directly. */
    if (!validate_string_len(root, "ha_base_url", sizeof(((app_config_t *)0)->ha_base_url)) ||
        !validate_string_len(root, "ha_token", sizeof(((app_config_t *)0)->ha_token)) ||
        !validate_string_len(root, "ha_tiles_config", HA_TILES_CONFIG_MAX)) {
        cJSON_Delete(root);
        return send_400(req, "Home Assistant field too long");
    }
    /* Validate the layout before it can reach NVS. ha_dashboard_parse accepts
     * both the current grid schema and legacy row layouts (migrating the
     * latter), and rejects overlaps, out-of-bounds cells and unsupported tile
     * sizes. */
    cJSON *layout_item = cJSON_GetObjectItem(root, "ha_tiles_config");
    if (cJSON_IsString(layout_item) && layout_item->valuestring &&
        layout_item->valuestring[0] != '\0') {
        static EXT_RAM_BSS_ATTR ha_dashboard_t layout;   /* ~7.6 KB: PSRAM, off the httpd stack */
        char err[96];
        if (ha_dashboard_parse(layout_item->valuestring, &layout, err, sizeof(err)) != 0) {
            cJSON_Delete(root);
            char msg[128];
            snprintf(msg, sizeof(msg), "Invalid HA layout: %.90s", err);
            return send_400(req, msg);
        }
    }
    /* A base URL, when present, must be an http(s) URL. Empty clears it. */
    cJSON *base_item = cJSON_GetObjectItem(root, "ha_base_url");
    if (cJSON_IsString(base_item) && base_item->valuestring[0] != '\0') {
        const char *u = base_item->valuestring;
        bool http_scheme = (strncmp(u, "http://", 7) == 0 || strncmp(u, "https://", 8) == 0);
        if (!http_scheme || !validate_url_format(u)) {
            cJSON_Delete(root);
            return send_400(req, "ha_base_url must start with http:// or https://");
        }
    }

    /* Preview: apply live, persist nothing. Absent/false => save as before. */
    bool preview = cJSON_IsTrue(cJSON_GetObjectItem(root, "preview"));

    app_config_t *cfg = config_snapshot_for_request(req);
    if (!cfg) {
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    JSON_TO_BOOL(root,   "ha_enabled",           cfg->ha_enabled);
    JSON_TO_STRING(root, "ha_base_url",          cfg->ha_base_url);
    /* GET hands out "********" in place of the token; a round-tripped sentinel
     * means "keep the stored token". Drop the key so the key-present-gated copy
     * below leaves the snapshot's value alone (same as strip_masked_secrets()). */
    {
        cJSON *tok = cJSON_GetObjectItem(root, "ha_token");
        if (cJSON_IsString(tok) && strcmp(tok->valuestring, "********") == 0) {
            cJSON_DeleteItemFromObject(root, "ha_token");
        }
    }
    JSON_TO_STRING(root, "ha_token",             cfg->ha_token);
    JSON_TO_INT(root,    "ha_update_interval_s", cfg->ha_update_interval_s);

    /* Tiles no longer live in app_config_t; persist to the dedicated NVS key via
     * the setter, but only when the key is present so a scalar-only POST does not
     * blank existing tiles (mirrors JSON_TO_STRING's key-present semantics). The
     * setter clamps to HA_TILES_CONFIG_MAX-1 and updates the getter cache so the
     * live-apply refresh below reads the new value. */
    cJSON *tiles_item = cJSON_GetObjectItem(root, "ha_tiles_config");
    if (cJSON_IsString(tiles_item) && tiles_item->valuestring) {
        esp_err_t te = preview ? app_config_set_ha_tiles_ram(tiles_item->valuestring)
                               : app_config_set_ha_tiles(tiles_item->valuestring);
        if (te != ESP_OK) ESP_LOGW(TAG, "ha tiles apply failed: %s", esp_err_to_name(te));
    }

    cJSON_Delete(root);

    /* Single atomic memcpy under the config mutex, + NVS persist unless preview.
     * validate_config (inside both save and apply) clamps ha_update_interval_s
     * to 5..300 and NUL-terminates the char arrays. The _preview variant also
     * leaves the unsaved-changes flag untouched. */
    if (preview) {
        app_config_apply_preview(cfg);
    } else {
        app_config_save(cfg);
    }

    /* Live apply (cache drop + widget rebuild + show/hide + nav + task). */
    ha_page_apply_live(cfg->ha_enabled);

    heap_caps_free(cfg);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, preview ? "{\"success\":true,\"preview\":true}"
                                 : "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* Buffer sizes for the resolved credentials, taken from the config fields. */
#define HA_BASE_BUF   sizeof(((app_config_t *)0)->ha_base_url)
#define HA_TOKEN_BUF  sizeof(((app_config_t *)0)->ha_token)

/**
 * Resolve the base URL + token for an outbound HA request: start from the saved
 * config, then override each with the live (possibly unsaved) value sent as an
 * X-HA-BASE / X-HA-TOKEN request header, so Probe and Test work before Save.
 * Headers (not query params) keep the bearer token out of any request-URI log.
 *
 * @p base must be HA_BASE_BUF bytes, @p token HA_TOKEN_BUF bytes; both are always
 * NUL-terminated on a true return. Returns false only when the PSRAM config copy
 * could not be allocated, in which case the 500 has ALREADY been sent and the
 * caller just returns ESP_FAIL. The config copy is freed before returning --
 * app_config_t is ~8.6 KB and must never sit on the httpd stack.
 */
static bool ha_resolve_credentials(httpd_req_t *req, char *base, char *token)
{
    app_config_t *cfg = config_snapshot_for_request(req);
    if (!cfg) {
        return false;
    }
    strlcpy(base, cfg->ha_base_url, HA_BASE_BUF);
    strlcpy(token, cfg->ha_token, HA_TOKEN_BUF);
    heap_caps_free(cfg);

    size_t hlen = httpd_req_get_hdr_value_len(req, "X-HA-BASE");
    if (hlen > 0 && hlen < HA_BASE_BUF) {
        char hval[HA_BASE_BUF];
        if (httpd_req_get_hdr_value_str(req, "X-HA-BASE", hval, sizeof(hval)) == ESP_OK) {
            strlcpy(base, hval, HA_BASE_BUF);
        }
    }
    hlen = httpd_req_get_hdr_value_len(req, "X-HA-TOKEN");
    if (hlen > 0 && hlen < HA_TOKEN_BUF) {
        char tval[HA_TOKEN_BUF];
        /* The form field shows the "********" sentinel for a stored token; that
         * is not a token, so keep the saved value in that case. */
        if (httpd_req_get_hdr_value_str(req, "X-HA-TOKEN", tval, sizeof(tval)) == ESP_OK &&
            strcmp(tval, "********") != 0) {
            strlcpy(token, tval, HA_TOKEN_BUF);
        }
    }
    return true;
}

/* ── /api/ha-probe & /api/ha-test: async offload ───────────────────────
 *
 * Both used to run ha_client_fetch_* inline on the single httpd task, blocking
 * every admin request for up to the 10 s HA timeout and forcing the 40 KB httpd
 * stack reservation. They now hand a small PSRAM context to web_async, whose
 * PSRAM-stack worker does the outbound HTTP and sends the response. */
typedef struct {
    char base[HA_BASE_BUF];
    char token[HA_TOKEN_BUF];
    char entity[160];
} ha_probe_job_ctx_t;

static void ha_probe_job(httpd_req_t *req, void *vctx)
{
    ha_probe_job_ctx_t *ctx = (ha_probe_job_ctx_t *)vctx;
    cJSON *ent = ha_client_fetch_entity(ctx->base, ctx->token, ctx->entity);
    if (ent == NULL) {
        ESP_LOGW(TAG, "HA probe: fetch failed for entity %s", ctx->entity);
        httpd_resp_set_status(req, "502 Bad Gateway");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"error\":\"Failed to reach Home Assistant\"}", HTTPD_RESP_USE_STRLEN);
        return;
    }
    send_json_response(req, ent);
}

/**
 * @brief GET /api/ha-probe?entity=<entity_id>  -- fetch one HA entity through
 *        the device and forward the parsed entity JSON.
 */
esp_err_t ha_probe_get_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);

    char base[HA_BASE_BUF];
    char token[HA_TOKEN_BUF];
    if (!ha_resolve_credentials(req, base, token)) {
        return ESP_FAIL;   /* 500 already sent */
    }

    char entity[160] = {0};
    char qbuf[256] = {0};
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        httpd_query_key_value(qbuf, "entity", entity, sizeof(entity));
    }
    if (entity[0] == '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"error\":\"entity parameter required\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    if (base[0] == '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"error\":\"Home Assistant base URL not configured\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    ha_probe_job_ctx_t *ctx = heap_caps_calloc(1, sizeof(*ctx), MALLOC_CAP_SPIRAM);
    if (!ctx) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    strlcpy(ctx->base, base, sizeof(ctx->base));
    strlcpy(ctx->token, token, sizeof(ctx->token));
    strlcpy(ctx->entity, entity, sizeof(ctx->entity));
    if (web_async_submit(req, ha_probe_job, ctx, sizeof(*ctx)) != ESP_OK) {
        return web_async_send_busy(req);
    }
    return ESP_OK;
}

typedef struct {
    char base[HA_BASE_BUF];
    char token[HA_TOKEN_BUF];
} ha_test_job_ctx_t;

static void ha_test_job(httpd_req_t *req, void *vctx)
{
    ha_test_job_ctx_t *ctx = (ha_test_job_ctx_t *)vctx;
    cJSON *upstream = NULL;
    int status = ha_client_fetch_config(ctx->base, ctx->token, &upstream);

    bool ok = false;
    const char *stage = "not_ha";
    const char *version = "";
    const char *location_name = "";

    if (status == 0) {
        stage = "unreachable";
    } else if (status == 401 || status == 403) {
        stage = "auth";
    } else if (status == 200) {
        cJSON *v = upstream ? cJSON_GetObjectItem(upstream, "version") : NULL;
        if (cJSON_IsString(v) && v->valuestring != NULL && v->valuestring[0] != '\0') {
            ok = true;
            stage = "ok";
            version = v->valuestring;
            cJSON *ln = cJSON_GetObjectItem(upstream, "location_name");
            if (cJSON_IsString(ln) && ln->valuestring != NULL) {
                location_name = ln->valuestring;
            }
        }
    }

    ESP_LOGI(TAG, "HA test: %s (stage=%s, status=%d)", ctx->base, stage, status);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        if (upstream) cJSON_Delete(upstream);
        httpd_resp_send_500(req);
        return;
    }
    cJSON_AddBoolToObject(root,   "ok",            ok);
    cJSON_AddStringToObject(root, "stage",         stage);
    cJSON_AddNumberToObject(root, "status",        status);
    cJSON_AddStringToObject(root, "version",       version);
    cJSON_AddStringToObject(root, "location_name", location_name);
    if (upstream) cJSON_Delete(upstream);
    send_json_response(req, root);
}

/**
 * @brief GET /api/ha-test  -- verify the Home Assistant base URL + token.
 *        Reports {"ok", "stage", "status", "version", "location_name"}.
 */
esp_err_t ha_test_get_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);

    char base[HA_BASE_BUF];
    char token[HA_TOKEN_BUF];
    if (!ha_resolve_credentials(req, base, token)) {
        return ESP_FAIL;   /* 500 already sent */
    }
    if (base[0] == '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"error\":\"Home Assistant base URL not configured\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    ha_test_job_ctx_t *ctx = heap_caps_calloc(1, sizeof(*ctx), MALLOC_CAP_SPIRAM);
    if (!ctx) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    strlcpy(ctx->base, base, sizeof(ctx->base));
    strlcpy(ctx->token, token, sizeof(ctx->token));
    if (web_async_submit(req, ha_test_job, ctx, sizeof(*ctx)) != ESP_OK) {
        return web_async_send_busy(req);
    }
    return ESP_OK;
}

/* Raw entity-id domain prefix (text before the first dot). Kept independent of
 * ha_domain_t: the dashboard tile enum only covers tile-capable domains, while
 * presence bindings also need person/device_tracker and the entity picker
 * shows every domain. */
static void ha_entity_domain_raw(const char *entity_id, char *out, size_t out_len)
{
    if (!out || out_len == 0) return;
    out[0] = '\0';
    if (!entity_id) return;
    const char *dot = strchr(entity_id, '.');
    if (!dot || dot == entity_id) return;
    size_t n = (size_t)(dot - entity_id);
    if (n >= out_len) n = out_len - 1;
    memcpy(out, entity_id, n);
    out[n] = '\0';
}

/* True when domains_csv is empty (no filter) or contains the entity's domain.
 * Case-insensitive comma-separated match, e.g. "person,device_tracker". */
static bool ha_entity_domain_allowed(const char *entity_id, const char *domains_csv)
{
    if (!domains_csv || domains_csv[0] == '\0') return true;
    const char *dot = strchr(entity_id, '.');
    if (!dot || dot == entity_id) return false;
    size_t dlen = (size_t)(dot - entity_id);
    const char *p = domains_csv;
    while (*p) {
        while (*p == ',' || *p == ' ') p++;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && end[-1] == ' ') end--;
        if ((size_t)(end - start) == dlen &&
            strncasecmp(start, entity_id, dlen) == 0) {
            return true;
        }
    }
    return false;
}

/* ── /api/ha-entities: async fetch + short-lived compact cache ─────────
 *
 * Fetching /api/states is 100s of KB and parsing it allocates a large cJSON
 * tree. Keep the compact response for a short TTL so repeated builder/presence
 * loads do not re-hit Home Assistant, and run misses on the web_async worker
 * so the httpd task stays responsive. Cache keys hash base+token+domain filter
 * so changing credentials naturally misses the old entry. */
#define HA_ENT_CACHE_SLOTS     2
#define HA_ENT_CACHE_TTL_US    (45LL * 1000000LL)

typedef struct {
    uint64_t key;
    int64_t  ts_us;
    char    *body;
    size_t   len;
} ha_ent_cache_slot_t;

static ha_ent_cache_slot_t s_ent_cache[HA_ENT_CACHE_SLOTS];
static SemaphoreHandle_t   s_ent_cache_mux = NULL;

static uint64_t ha_ent_cache_key(const char *base, const char *token, const char *domains)
{
    uint64_t h = 1469598103934665603ULL;
    const char *parts[3] = { base ? base : "", token ? token : "", domains ? domains : "" };
    for (int p = 0; p < 3; p++) {
        for (const unsigned char *s = (const unsigned char *)parts[p]; *s; s++) {
            h ^= (uint64_t)*s;
            h *= 1099511628211ULL;
        }
        h ^= 0xffu;
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

static void ha_ent_cache_ensure_mux(void)
{
    if (!s_ent_cache_mux) {
        s_ent_cache_mux = xSemaphoreCreateMutex();
    }
}

static char *ha_ent_cache_get(uint64_t key, size_t *out_len)
{
    if (!out_len) return NULL;
    *out_len = 0;
    ha_ent_cache_ensure_mux();
    if (!s_ent_cache_mux) return NULL;

    char *copy = NULL;
    size_t len = 0;
    int64_t now = esp_timer_get_time();
    if (xSemaphoreTake(s_ent_cache_mux, pdMS_TO_TICKS(50)) != pdTRUE) return NULL;
    for (int i = 0; i < HA_ENT_CACHE_SLOTS; i++) {
        ha_ent_cache_slot_t *sl = &s_ent_cache[i];
        if (sl->body && sl->key == key) {
            if (now - sl->ts_us <= HA_ENT_CACHE_TTL_US) {
                copy = heap_caps_malloc(sl->len ? sl->len : 1, MALLOC_CAP_SPIRAM);
                if (copy) {
                    memcpy(copy, sl->body, sl->len);
                    len = sl->len;
                }
            } else {
                heap_caps_free(sl->body);
                sl->body = NULL;
                sl->len = 0;
                sl->key = 0;
            }
            break;
        }
    }
    xSemaphoreGive(s_ent_cache_mux);
    if (copy) *out_len = len;
    return copy;
}

static void ha_ent_cache_put(uint64_t key, const char *body, size_t len)
{
    if (!body || len == 0) return;
    ha_ent_cache_ensure_mux();
    if (!s_ent_cache_mux) return;
    char *copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (!copy) return;
    memcpy(copy, body, len);

    int target = 0;
    int64_t oldest = INT64_MAX;
    if (xSemaphoreTake(s_ent_cache_mux, pdMS_TO_TICKS(100)) == pdTRUE) {
        for (int i = 0; i < HA_ENT_CACHE_SLOTS; i++) {
            if (!s_ent_cache[i].body) { target = i; oldest = -1; break; }
            if (s_ent_cache[i].key == key) { target = i; oldest = -1; break; }
            if (s_ent_cache[i].ts_us < oldest) { oldest = s_ent_cache[i].ts_us; target = i; }
        }
        if (s_ent_cache[target].body) heap_caps_free(s_ent_cache[target].body);
        s_ent_cache[target].key = key;
        s_ent_cache[target].ts_us = esp_timer_get_time();
        s_ent_cache[target].body = copy;
        s_ent_cache[target].len = len;
        copy = NULL;
        xSemaphoreGive(s_ent_cache_mux);
    }
    if (copy) heap_caps_free(copy);
}

typedef struct {
    char     base[HA_BASE_BUF];
    char     token[HA_TOKEN_BUF];
    char     domains[128];
    uint64_t cache_key;
} ha_entities_job_ctx_t;

static void ha_entities_job(httpd_req_t *req, void *vctx)
{
    ha_entities_job_ctx_t *ctx = (ha_entities_job_ctx_t *)vctx;
    bool filtered = ctx->domains[0] != '\0';

    cJSON *states = ha_client_fetch_states(ctx->base, ctx->token);
    if (!states) {
        httpd_resp_set_status(req, "502 Bad Gateway");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"error\":\"Could not read entities from Home Assistant\"}", HTTPD_RESP_USE_STRLEN);
        return;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        cJSON_Delete(states);
        httpd_resp_send_500(req);
        return;
    }
    cJSON *arr = cJSON_AddArrayToObject(root, "entities");
    if (!arr) {
        cJSON_Delete(states);
        cJSON_Delete(root);
        httpd_resp_send_500(req);
        return;
    }

    const int max_entities = filtered ? 1500 : 600;
    int n = 0;
    int total = 0;
    bool truncated = false;
    cJSON *e = NULL;
    cJSON_ArrayForEach(e, states) {
        if (!cJSON_IsObject(e)) continue;
        cJSON *eid = cJSON_GetObjectItem(e, "entity_id");
        if (!cJSON_IsString(eid) || !eid->valuestring || !strchr(eid->valuestring, '.')) {
            continue;
        }
        if (!ha_entity_domain_allowed(eid->valuestring, ctx->domains)) continue;
        total++;
        if (n >= max_entities) {
            truncated = true;
            continue;
        }
        cJSON *attrs = cJSON_GetObjectItem(e, "attributes");
        cJSON *fn = attrs ? cJSON_GetObjectItem(attrs, "friendly_name") : NULL;
        cJSON *st = cJSON_GetObjectItem(e, "state");
        char domain[32];
        ha_entity_domain_raw(eid->valuestring, domain, sizeof(domain));

        cJSON *item = cJSON_CreateObject();
        if (!item) {
            truncated = true;
            break;
        }
        cJSON_AddStringToObject(item, "entity_id", eid->valuestring);
        cJSON_AddStringToObject(item, "name",
                                (cJSON_IsString(fn) && fn->valuestring && fn->valuestring[0])
                                    ? fn->valuestring : eid->valuestring);
        cJSON_AddStringToObject(item, "domain", domain);
        cJSON_AddStringToObject(item, "state",
                                (cJSON_IsString(st) && st->valuestring) ? st->valuestring : "");
        cJSON_AddItemToArray(arr, item);
        n++;
    }
    cJSON_Delete(states);

    cJSON_AddNumberToObject(root, "total", total);
    cJSON_AddBoolToObject(root, "truncated", truncated);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) {
        httpd_resp_send_500(req);
        return;
    }
    size_t out_len = strlen(out);
    ha_ent_cache_put(ctx->cache_key, out, out_len);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, out, out_len);
    cJSON_free(out);
}

/**
 * @brief GET /api/ha-entities -- compact entity list for the dashboard builder
 *        and presence pickers. Served from a short-lived cache when fresh;
 *        misses are fetched off the httpd worker.
 */
esp_err_t ha_entities_get_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);

    char base[HA_BASE_BUF];
    char token[HA_TOKEN_BUF];
    if (!ha_resolve_credentials(req, base, token)) {
        return ESP_FAIL;   /* 500 already sent */
    }
    if (base[0] == '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"error\":\"Home Assistant base URL not configured\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    char domain_filter[128] = {0};
    char qbuf[160] = {0};
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        if (httpd_query_key_value(qbuf, "domains", domain_filter,
                                  sizeof(domain_filter)) != ESP_OK) {
            domain_filter[0] = '\0';
        }
    }

    uint64_t key = ha_ent_cache_key(base, token, domain_filter);
    size_t cached_len = 0;
    char *cached = ha_ent_cache_get(key, &cached_len);
    if (cached) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, cached, cached_len);
        heap_caps_free(cached);
        return ESP_OK;
    }

    ha_entities_job_ctx_t *ctx = heap_caps_calloc(1, sizeof(*ctx), MALLOC_CAP_SPIRAM);
    if (!ctx) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    strlcpy(ctx->base, base, sizeof(ctx->base));
    strlcpy(ctx->token, token, sizeof(ctx->token));
    strlcpy(ctx->domains, domain_filter, sizeof(ctx->domains));
    ctx->cache_key = key;
    if (web_async_submit(req, ha_entities_job, ctx, sizeof(*ctx)) != ESP_OK) {
        return web_async_send_busy(req);
    }
    return ESP_OK;
}

/* ── GET/POST /api/ha-pages — sub-page count + default page ────────────
 *
 * The page count and each tile's page live in the ha_tiles blob (schema v3);
 * this endpoint lets the Behavior tab read the count and change which page the
 * display opens on without round-tripping the whole blob through /api/config.
 */

static void ha_parse_or_default(ha_dashboard_t *layout)
{
    char err[96];
    if (ha_dashboard_parse(app_config_get_ha_tiles(), layout, err, sizeof(err)) != 0) {
        memset(layout, 0, sizeof(*layout));
        layout->version = HA_DASH_SCHEMA_VERSION;
        layout->cols = HA_DASH_GRID_COLS;
        layout->rows = HA_DASH_GRID_ROWS;
        layout->page_count = 1;
    }
}
