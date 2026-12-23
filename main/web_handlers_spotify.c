#include "web_server_internal.h"
#include "web_async.h"
#include "spotify_auth.h"
#include "spotify_client.h"
#include "spotify_presence.h"
#include "tasks.h"
#include "ui/nina_dashboard.h"    /* nina_dashboard_set_spotify_enabled */
#include "ui/nina_nav_arbiter.h"  /* nav_arbiter_notify_topology_changed */
#include "display_defs.h"         /* LVGL_LOCK_TIMEOUT_MS */
#include "bsp/esp-bsp.h"
#include "bsp/display.h"          /* bsp_display_lock / bsp_display_unlock */
#include "esp_heap_caps.h"
#include <string.h>

/**
 * @brief GET /api/spotify/config — return Spotify-related config fields.
 */
esp_err_t spotify_config_get_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    app_config_t *cfg = app_config_get();
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    cJSON_AddBoolToObject(root, "spotify_enabled", cfg->spotify_enabled);
    cJSON_AddStringToObject(root, "spotify_client_id", cfg->spotify_client_id);
    cJSON_AddNumberToObject(root, "spotify_poll_interval_ms", cfg->spotify_poll_interval_ms);
    cJSON_AddBoolToObject(root, "spotify_show_progress_bar", cfg->spotify_show_progress_bar);
    cJSON_AddBoolToObject(root, "spotify_minimal_mode", cfg->spotify_minimal_mode);
    cJSON_AddBoolToObject(root, "spotify_scroll_text", cfg->spotify_scroll_text);
    cJSON_AddNumberToObject(root, "spotify_overlay_timeout_s", cfg->spotify_overlay_timeout_s);
    cJSON_AddBoolToObject(root, "spotify_overlay_visible", cfg->spotify_overlay_visible);

    return send_json_response(req, root);
}

/**
 * @brief POST /api/spotify/config — update Spotify-related config fields and save to NVS.
 */
esp_err_t spotify_config_post_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *root = receive_json_body(req, CONFIG_MAX_PAYLOAD);
    if (root == NULL) {
        return ESP_OK;  /* error response already sent */
    }

    /* Validate string lengths */
    if (!validate_string_len(root, "spotify_client_id", sizeof(((app_config_t *)0)->spotify_client_id))) {
        cJSON_Delete(root);
        return send_400(req, "spotify_client_id too long");
    }

    /* Work on a mutex-protected snapshot copy; never field-write the live config. */
    app_config_t *cfg = config_snapshot_for_request(req);
    if (!cfg) {
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    JSON_TO_BOOL(root, "spotify_enabled", cfg->spotify_enabled);
    JSON_TO_STRING(root, "spotify_client_id", cfg->spotify_client_id);
    cJSON *spi_item = cJSON_GetObjectItem(root, "spotify_poll_interval_ms");
    if (cJSON_IsNumber(spi_item)) {
        int v = spi_item->valueint;
        if (v < 1000) v = 1000;
        if (v > 60000) v = 60000;
        cfg->spotify_poll_interval_ms = (uint16_t)v;
    }
    JSON_TO_BOOL(root, "spotify_show_progress_bar", cfg->spotify_show_progress_bar);
    JSON_TO_BOOL(root, "spotify_minimal_mode", cfg->spotify_minimal_mode);
    JSON_TO_BOOL(root, "spotify_scroll_text", cfg->spotify_scroll_text);
    cJSON *sot_item = cJSON_GetObjectItem(root, "spotify_overlay_timeout_s");
    if (cJSON_IsNumber(sot_item)) {
        int v = sot_item->valueint;
        if (v < 0) v = 0;
        if (v > 255) v = 255;   /* uint8_t; 0 = never hide */
        cfg->spotify_overlay_timeout_s = (uint8_t)v;
    }
    JSON_TO_BOOL(root, "spotify_overlay_visible", cfg->spotify_overlay_visible);

    cJSON_Delete(root);

    /* Single atomic memcpy under mutex + NVS persist. */
    app_config_save(cfg);

    /* Live apply: the poll task reads the live config (now updated by save) on
     * its next cycle; ensure it is running when the feature is enabled. */
    bool spotify_enabled = cfg->spotify_enabled;
    heap_caps_free(cfg);

    /* The Spotify page is created lazily on first enable (and dropped from
     * navigation on disable), so a runtime toggle must reach the dashboard —
     * otherwise the page only appears after a reboot. LVGL work, so it runs
     * under the display lock; a timeout is not fatal, the next toggle retries. */
    if (bsp_display_lock(LVGL_LOCK_TIMEOUT_MS)) {
        nina_dashboard_set_spotify_enabled(spotify_enabled);
        bsp_display_unlock();
    }
    nav_arbiter_notify_topology_changed();

    if (spotify_enabled) {
        spotify_ensure_task_running();
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/**
 * @brief GET /api/spotify/callback — serves an inline HTML page that extracts
 *        the auth code from URL params, reads code_verifier from sessionStorage,
 *        and POSTs both to /api/spotify/token-exchange.
 */
esp_err_t spotify_callback_get_handler(httpd_req_t *req)
{
    static const char callback_html[] =
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>Spotify Login</title>"
        "<style>"
        "body{font-family:sans-serif;display:flex;justify-content:center;align-items:center;"
        "min-height:100vh;margin:0;background:#1a1a2e;color:#e0e0e0;}"
        ".card{background:#16213e;padding:2em;border-radius:12px;text-align:center;max-width:400px;}"
        ".ok{color:#1db954;} .err{color:#e74c3c;}"
        "</style></head><body>"
        "<div class=\"card\" id=\"msg\">Completing login...</div>"
        "<script>"
        "(async()=>{"
        "const el=document.getElementById('msg');"
        "try{"
        "const p=new URLSearchParams(window.location.search);"
        "const code=p.get('code');"
        "const err=p.get('error');"
        "if(err){el.innerHTML='<span class=\"err\">Login denied: '+err+'</span>';return;}"
        "if(!code){el.innerHTML='<span class=\"err\">No authorization code received.</span>';return;}"
        "const cv=sessionStorage.getItem('spotify_code_verifier');"
        "if(!cv){el.innerHTML='<span class=\"err\">Missing code verifier. Please retry login from the config page.</span>';return;}"
        "const ru=sessionStorage.getItem('spotify_redirect_uri')||window.location.origin+'/api/spotify/callback';"
        "const r=await fetch('/api/spotify/token-exchange',{"
        "method:'POST',headers:{'Content-Type':'application/json'},"
        "body:JSON.stringify({code:code,code_verifier:cv,redirect_uri:ru})"
        "});"
        "const j=await r.json();"
        "if(j.success){"
        "sessionStorage.removeItem('spotify_code_verifier');"
        "sessionStorage.removeItem('spotify_redirect_uri');"
        "el.innerHTML='<span class=\"ok\">Login successful!</span><br>Redirecting...';"
        "setTimeout(()=>window.location.href='/',2000);"
        "}else{"
        "el.innerHTML='<span class=\"err\">Login failed: '+(j.error||'unknown error')+'</span>';"
        "}"
        "}catch(e){el.innerHTML='<span class=\"err\">Error: '+e.message+'</span>';}"
        "})();"
        "</script></body></html>";

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, callback_html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

typedef struct {
    char code[1024];
    char verifier[512];
    char redirect[512];
} spotify_token_job_ctx_t;

static void spotify_token_job(httpd_req_t *req, void *vctx)
{
    spotify_token_job_ctx_t *ctx = (spotify_token_job_ctx_t *)vctx;
    esp_err_t err = spotify_auth_exchange_code(ctx->code, ctx->verifier, ctx->redirect);
    httpd_resp_set_type(req, "application/json");
    if (err == ESP_OK) {
        /* A newly linked slot may now be presence-gated; reload bindings and
         * let the poll task reconcile immediately. */
        spotify_presence_reset();
        spotify_kick_poll();
        httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    } else {
        httpd_resp_send(req, "{\"success\":false,\"error\":\"Token exchange failed\"}", HTTPD_RESP_USE_STRLEN);
    }
}

/**
 * @brief POST /api/spotify/token-exchange — receives {code, code_verifier, redirect_uri},
 *        exchanges for tokens via spotify_auth_exchange_code().
 */
esp_err_t spotify_token_exchange_post_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *root = receive_json_body(req, CONFIG_MAX_PAYLOAD);
    if (root == NULL) {
        return ESP_OK;  /* error response already sent */
    }

    cJSON *code_item = cJSON_GetObjectItem(root, "code");
    cJSON *verifier_item = cJSON_GetObjectItem(root, "code_verifier");
    cJSON *redirect_item = cJSON_GetObjectItem(root, "redirect_uri");

    if (!cJSON_IsString(code_item) || !cJSON_IsString(verifier_item) || !cJSON_IsString(redirect_item)) {
        cJSON_Delete(root);
        return send_400(req, "Missing required fields: code, code_verifier, redirect_uri");
    }

    if (strlen(code_item->valuestring) >= sizeof(((spotify_token_job_ctx_t *)0)->code) ||
        strlen(verifier_item->valuestring) >= sizeof(((spotify_token_job_ctx_t *)0)->verifier) ||
        strlen(redirect_item->valuestring) >= sizeof(((spotify_token_job_ctx_t *)0)->redirect)) {
        cJSON_Delete(root);
        return send_400(req, "Token exchange field too long");
    }

    spotify_token_job_ctx_t *ctx = heap_caps_calloc(1, sizeof(*ctx), MALLOC_CAP_SPIRAM);
    if (!ctx) {
        cJSON_Delete(root);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    strlcpy(ctx->code, code_item->valuestring, sizeof(ctx->code));
    strlcpy(ctx->verifier, verifier_item->valuestring, sizeof(ctx->verifier));
    strlcpy(ctx->redirect, redirect_item->valuestring, sizeof(ctx->redirect));
    cJSON_Delete(root);

    if (web_async_submit(req, spotify_token_job, ctx, sizeof(*ctx)) != ESP_OK) {
        return web_async_send_busy(req);
    }
    return ESP_OK;
}

/**
 * @brief POST /api/spotify/logout — clears stored tokens.
 */
esp_err_t spotify_logout_post_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    spotify_auth_logout();
    spotify_presence_reset();
    spotify_kick_poll();

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/**
 * @brief GET /api/spotify/status — returns auth state and current playback info.
 */
esp_err_t spotify_status_get_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    /* Auth state */
    spotify_auth_state_t state = spotify_auth_get_state();
    const char *state_str = "none";
    if (state == SPOTIFY_AUTH_AUTHORIZED) state_str = "authorized";
    else if (state == SPOTIFY_AUTH_ERROR) state_str = "error";
    cJSON_AddStringToObject(root, "auth_state", state_str);

    /* Playback info */
    spotify_playback_t pb;
    spotify_client_get_cached_playback(&pb);
    cJSON_AddBoolToObject(root, "is_playing", pb.is_playing);
    cJSON_AddStringToObject(root, "track", pb.track_title);
    cJSON_AddStringToObject(root, "artist", pb.artist_name);
    cJSON_AddStringToObject(root, "album", pb.album_name);
    cJSON_AddNumberToObject(root, "active_slot", spotify_auth_get_active_slot());
    cJSON_AddBoolToObject(root, "presence_active", spotify_presence_account_active());
    cJSON_AddBoolToObject(root, "suspended", spotify_presence_is_suspended());

    return send_json_response(req, root);
}

static void spotify_devices_job(httpd_req_t *req, void *unused)
{
    (void)unused;
    if (!spotify_presence_account_active()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"error\":\"Spotify account is paused by presence\"}",
                        HTTPD_RESP_USE_STRLEN);
        return;
    }
    char *json = NULL;
    size_t len = 0;
    if (spotify_client_get_devices_json(&json, &len) != ESP_OK || !json) {
        httpd_resp_set_status(req, "502 Bad Gateway");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"error\":\"Could not list Spotify devices\"}", HTTPD_RESP_USE_STRLEN);
        return;
    }

    /* Wrap the device array with the currently selected target so the picker
     * can show it without a second request. */
    cJSON *dev_root = cJSON_Parse(json);
    heap_caps_free(json);
    cJSON *wrap = cJSON_CreateObject();
    if (!wrap) {
        if (dev_root) cJSON_Delete(dev_root);
        httpd_resp_send_500(req);
        return;
    }
    char target[64];
    spotify_client_get_target_device(target, sizeof(target));
    cJSON_AddStringToObject(wrap, "target_device", target);
    if (dev_root) {
        cJSON_AddItemToObject(wrap, "devices", dev_root);
    } else {
        cJSON_AddArrayToObject(wrap, "devices");
    }
    send_json_response(req, wrap);
}

/**
 * @brief GET /api/spotify/devices — proxy GET /me/player/devices for the picker.
 */
esp_err_t spotify_devices_get_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    if (!spotify_presence_account_active()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"error\":\"Spotify account is paused by presence\"}",
                        HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    if (web_async_submit(req, spotify_devices_job, NULL, 0) != ESP_OK) {
        return web_async_send_busy(req);
    }
    return ESP_OK;
}

/**
 * @brief POST /api/spotify/device — {device_id:"..."} selects the control
 *        target ("" = active device) and, when non-empty, transfers playback.
 */
esp_err_t spotify_device_post_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    if (!spotify_presence_account_active()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"success\":false,\"error\":\"Spotify account is paused by presence\"}",
                        HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    cJSON *root = receive_json_body(req, CONFIG_MAX_PAYLOAD);
    if (root == NULL) return ESP_OK;

    cJSON *id_item = cJSON_GetObjectItem(root, "device_id");
    const char *id = (cJSON_IsString(id_item) && id_item->valuestring) ? id_item->valuestring : "";
    /* Stage the target and let the poll task apply it over its shared keep-alive
     * connection. Staging updates the in-RAM target immediately (so the API's
     * next GET is consistent) and is consumed by exactly one TRANSFER action,
     * which prevents a stale staged pick from racing a later web selection. */
    spotify_client_stage_transfer(id);
    cJSON_Delete(root);

    if (spotify_action_queue) {
        spotify_action_t action = SPOTIFY_ACTION_TRANSFER;
        if (xQueueSend(spotify_action_queue, &action, 0) == pdTRUE) {
            spotify_kick_poll();
        }
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}


/** Presence state name used by the admin UI. */
static const char *presence_state_name(spotify_presence_state_t state)
{
    switch (state) {
        case SPOTIFY_PRESENCE_HOME:    return "home";
        case SPOTIFY_PRESENCE_AWAY:    return "away";
        case SPOTIFY_PRESENCE_UNBOUND: return "unbound";
        case SPOTIFY_PRESENCE_UNKNOWN:
        default:                       return "unknown";
    }
}

/** HA entity ids are lower-case domain.object_id; reject URL/path tricks. */
static bool valid_presence_entity(const char *entity)
{
    if (!entity || entity[0] == '\0') return true;   /* empty clears */
    size_t len = strlen(entity);
    if (len >= SPOTIFY_PRESENCE_ENTITY_MAX) return false;
    const char *dot = strchr(entity, '.');
    if (!dot || dot == entity || dot[1] == '\0') return false;
    if (strchr(dot + 1, '.')) return false;
    for (const char *p = entity; *p; p++) {
        if (*p == '.') continue;
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_')) {
            return false;
        }
    }
    return true;
}

static esp_err_t send_presence_conflict(httpd_req_t *req, const char *message)
{
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    char buf[160];
    snprintf(buf, sizeof(buf), "{\"success\":false,\"error\":\"%s\"}", message);
    httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/**
 * @brief GET /api/spotify/accounts — enumerate account slots + presence bindings.
 */
esp_err_t spotify_accounts_get_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    const app_config_t *cfg = app_config_get();
    cJSON_AddNumberToObject(root, "active", spotify_auth_get_active_slot());
    /* Evaluate account_active first: it lazily clears a stale paused flag after
     * a manual switch to an eligible slot. */
    bool presence_active = spotify_presence_account_active();
    cJSON_AddBoolToObject(root, "presence_active", presence_active);
    cJSON_AddBoolToObject(root, "suspended", spotify_presence_is_suspended());
    cJSON_AddBoolToObject(root, "ha_configured",
                          cfg->ha_base_url[0] != '\0' && cfg->ha_token[0] != '\0');

    cJSON *arr = cJSON_AddArrayToObject(root, "accounts");
    int count = spotify_auth_account_count();
    for (int i = 0; arr && i < count; i++) {
        char label[32];
        char entity[SPOTIFY_PRESENCE_ENTITY_MAX];
        char expected[SPOTIFY_PRESENCE_STATE_MAX];
        spotify_auth_get_slot_label(i, label, sizeof(label));
        spotify_auth_get_slot_presence(i, entity, sizeof(entity),
                                       expected, sizeof(expected));
        spotify_presence_slot_status_t st;
        spotify_presence_get_slot_status(i, &st);

        cJSON *o = cJSON_CreateObject();
        if (!o) break;
        cJSON_AddNumberToObject(o, "slot", i);
        cJSON_AddStringToObject(o, "label", label);
        cJSON_AddBoolToObject(o, "authorized", spotify_auth_slot_authorized(i));
        cJSON_AddStringToObject(o, "presence_entity", entity);
        cJSON_AddStringToObject(o, "presence_state", expected);
        cJSON_AddStringToObject(o, "presence_status", presence_state_name(st.state));
        cJSON_AddBoolToObject(o, "presence_fresh", st.fresh);
        cJSON_AddBoolToObject(o, "eligible", st.eligible);
        if (st.age_ms >= 0) {
            cJSON_AddNumberToObject(o, "presence_age_s", (double)(st.age_ms / 1000));
        } else {
            cJSON_AddNullToObject(o, "presence_age_s");
        }
        cJSON_AddItemToArray(arr, o);
    }
    return send_json_response(req, root);
}

/**
 * @brief POST /api/spotify/account — {slot:N[, label:"..."]} switches the
 *        active Spotify account (and optionally renames the slot).
 */
esp_err_t spotify_account_post_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *root = receive_json_body(req, CONFIG_MAX_PAYLOAD);
    if (root == NULL) return ESP_OK;

    cJSON *slot_item = cJSON_GetObjectItem(root, "slot");
    int slot = cJSON_IsNumber(slot_item) ? slot_item->valueint : -1;
    if (slot < 0 || slot >= spotify_auth_account_count()) {
        cJSON_Delete(root);
        return send_400(req, "Invalid account slot");
    }

    cJSON *label_item = cJSON_GetObjectItem(root, "label");
    if (cJSON_IsString(label_item) && label_item->valuestring && label_item->valuestring[0]) {
        char lbl[24];
        snprintf(lbl, sizeof(lbl), "%.23s", label_item->valuestring);
        spotify_auth_set_slot_label(slot, lbl);
    }
    cJSON_Delete(root);

    int active = spotify_auth_get_active_slot();
    if (slot != active && spotify_auth_slot_authorized(slot)) {
        /* A bound account may only become active while its person is home.
         * Use the cached sample (the poll task refreshes every 30 s) instead of
         * a blocking HA fetch on the httpd worker. Unknown/stale fails closed
         * and asks the UI to refresh presence. */
        char entity[SPOTIFY_PRESENCE_ENTITY_MAX];
        char expected[SPOTIFY_PRESENCE_STATE_MAX];
        spotify_auth_get_slot_presence(slot, entity, sizeof(entity),
                                       expected, sizeof(expected));
        if (entity[0] != '\0') {
            spotify_presence_slot_status_t st;
            spotify_presence_get_slot_status(slot, &st);
            if (!st.eligible) {
                if (st.state == SPOTIFY_PRESENCE_AWAY && st.fresh) {
                    return send_presence_conflict(req, "That person is not home");
                }
                spotify_presence_request_refresh();
                spotify_kick_poll();
                return send_presence_conflict(req,
                    "Presence is unknown; refreshing now, try again shortly");
            }
        }
    }

    esp_err_t err = spotify_auth_switch_slot(slot);
    if (err == ESP_OK) {
        spotify_presence_request_refresh();
        spotify_kick_poll();
    }

    httpd_resp_set_type(req, "application/json");
    if (err == ESP_OK) {
        httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    } else {
        httpd_resp_send(req, "{\"success\":false,\"error\":\"Could not switch account\"}", HTTPD_RESP_USE_STRLEN);
    }
    return ESP_OK;
}

/**
 * @brief POST /api/spotify/presence — {slot:N, entity:"person.x"[, state:""]}
 *        binds one Spotify account slot to an HA presence entity.
 */
esp_err_t spotify_presence_post_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *root = receive_json_body(req, CONFIG_MAX_PAYLOAD);
    if (root == NULL) return ESP_OK;

    cJSON *slot_item = cJSON_GetObjectItem(root, "slot");
    int slot = cJSON_IsNumber(slot_item) ? slot_item->valueint : -1;
    if (slot < 0 || slot >= spotify_auth_account_count()) {
        cJSON_Delete(root);
        return send_400(req, "Invalid account slot");
    }

    cJSON *ent_item = cJSON_GetObjectItem(root, "entity");
    const char *entity = cJSON_IsString(ent_item) && ent_item->valuestring
                             ? ent_item->valuestring : "";
    if (!valid_presence_entity(entity)) {
        cJSON_Delete(root);
        return send_400(req, "Invalid HA entity id");
    }

    cJSON *state_item = cJSON_GetObjectItem(root, "state");
    const char *expected = cJSON_IsString(state_item) && state_item->valuestring
                               ? state_item->valuestring : "";

    const app_config_t *cfg = app_config_get();
    if (entity[0] != '\0') {
        if (!spotify_auth_slot_authorized(slot)) {
            cJSON_Delete(root);
            return send_400(req, "Link this Spotify account first");
        }
        if (cfg->ha_base_url[0] == '\0' || cfg->ha_token[0] == '\0') {
            cJSON_Delete(root);
            return send_400(req, "Configure Home Assistant first");
        }
        if (strlen(expected) >= SPOTIFY_PRESENCE_STATE_MAX) {
            cJSON_Delete(root);
            return send_400(req, "Presence state too long");
        }
    } else {
        expected = "";
    }

    esp_err_t err = spotify_auth_set_slot_presence(slot, entity, expected);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    spotify_presence_reset_slot(slot);
    spotify_presence_request_refresh();
    spotify_kick_poll();

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/** @brief POST /api/spotify/presence/refresh — force an immediate presence poll. */
esp_err_t spotify_presence_refresh_post_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    spotify_presence_request_refresh();
    spotify_kick_poll();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

typedef struct {
    char action[16];
} spotify_control_job_ctx_t;

static void spotify_control_job(httpd_req_t *req, void *vctx)
{
    spotify_control_job_ctx_t *ctx = (spotify_control_job_ctx_t *)vctx;
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (!spotify_presence_account_active()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"success\":false,\"error\":\"Spotify account is paused by presence\"}",
                        HTTPD_RESP_USE_STRLEN);
        return;
    }
    if (strcmp(ctx->action, "play") == 0) err = spotify_client_play();
    else if (strcmp(ctx->action, "pause") == 0) err = spotify_client_pause();
    else if (strcmp(ctx->action, "next") == 0) err = spotify_client_next();
    else if (strcmp(ctx->action, "previous") == 0) err = spotify_client_previous();

    httpd_resp_set_type(req, "application/json");
    if (err == ESP_OK) {
        httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    } else {
        httpd_resp_send(req, "{\"success\":false,\"error\":\"Spotify API call failed\"}", HTTPD_RESP_USE_STRLEN);
    }
}

/**
 * @brief POST /api/spotify/control — accepts {action: "play"/"pause"/"next"/"previous"},
 *        calls the corresponding spotify_client function.
 */
esp_err_t spotify_control_post_handler(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char buf[256];
    int received = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (received <= 0) {
        return send_400(req, "Empty request body");
    }
    buf[received] = '\0';

    cJSON *root = cJSON_Parse(buf);
    if (root == NULL) {
        return send_400(req, "Invalid JSON");
    }

    cJSON *action_item = cJSON_GetObjectItem(root, "action");
    if (!cJSON_IsString(action_item)) {
        cJSON_Delete(root);
        return send_400(req, "Missing required field: action");
    }

    const char *action = action_item->valuestring;
    if (!spotify_presence_account_active()) {
        cJSON_Delete(root);
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"success\":false,\"error\":\"Spotify account is paused by presence\"}",
                        HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    if (strcmp(action, "play") != 0 && strcmp(action, "pause") != 0 &&
        strcmp(action, "next") != 0 && strcmp(action, "previous") != 0) {
        cJSON_Delete(root);
        return send_400(req, "Invalid action. Use: play, pause, next, previous");
    }
    spotify_control_job_ctx_t *ctx = heap_caps_calloc(1, sizeof(*ctx), MALLOC_CAP_SPIRAM);
    if (!ctx) {
        cJSON_Delete(root);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    strlcpy(ctx->action, action, sizeof(ctx->action));
    cJSON_Delete(root);
    if (web_async_submit(req, spotify_control_job, ctx, sizeof(*ctx)) != ESP_OK) {
        return web_async_send_busy(req);
    }
    return ESP_OK;
}
