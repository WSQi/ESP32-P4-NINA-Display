/**
 * @file web_handlers_brightness.c
 * @brief Admin API for automatic brightness rules.
 *
 *   GET  /api/brightness-config       -> {"config": {...canonical rules...}}
 *   POST /api/brightness-config       -> store + apply, returns the same shape
 *   GET  /api/brightness-auto         -> runtime status (class, rule, lux, ...)
 *   POST /api/brightness-auto/test    -> evaluate + apply now
 *   POST /api/brightness-auto/resume  -> clear the manual override and apply
 *
 * The rules blob lives in its own NVS key ("bright_cfg") like the HA tile
 * layout, so no app_config version bump is involved. All mutations reload the
 * scheduler; scheduled brightness changes never write NVS.
 */

#include "web_server_internal.h"

#include "app_config.h"
#include "auto_brightness.h"
#include "brightness_rules.h"

#include <string.h>

static const char *ambient_name(int id) {
    switch (id) {
    case BR_CLASS_DARK:   return "dark";
    case BR_CLASS_BRIGHT: return "bright";
    default:              return "unknown";
    }
}

static cJSON *canonical_config_object(void) {
    br_config_t cfg;
    auto_brightness_copy_config(&cfg);
    char canon[BRIGHTNESS_CONFIG_MAX];
    if (br_config_to_json(&cfg, canon, sizeof(canon)) <= 0) {
        return NULL;
    }
    cJSON *obj = cJSON_Parse(canon);
    if (!cJSON_IsObject(obj)) {
        cJSON_Delete(obj);
        return NULL;
    }
    return obj;
}

static cJSON *status_object(void) {
    auto_brightness_status_t st;
    auto_brightness_get_status(&st);

    br_config_t cfg;
    auto_brightness_copy_config(&cfg);

    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddBoolToObject(root, "enabled", st.enabled);
    cJSON_AddStringToObject(root, "ambient", ambient_name(st.class_id));
    cJSON_AddNumberToObject(root, "rule", st.active_rule);
    cJSON_AddNumberToObject(root, "level", st.target_level);
    cJSON_AddNumberToObject(root, "actual", st.target_actual);
    cJSON_AddNumberToObject(root, "applied", st.applied_actual);
    cJSON_AddNumberToObject(root, "override_remaining_s", st.override_remaining_s);
    cJSON_AddBoolToObject(root, "sleeping", st.sleeping);
    cJSON_AddBoolToObject(root, "sensor_valid", st.sensor_valid);
    cJSON_AddNumberToObject(root, "lux", st.sensor_lux);
    cJSON_AddNumberToObject(root, "sensor_age_s",
                            st.sensor_age_ms >= 0 ? (double)st.sensor_age_ms / 1000.0
                                                  : -1.0);
    cJSON_AddStringToObject(root, "sensor_entity", cfg.sensor);
    return root;
}

esp_err_t brightness_config_get_handler(httpd_req_t *req) {
    REQUIRE_AUTH(req);
    cJSON *root = cJSON_CreateObject();
    cJSON *cfg = canonical_config_object();
    if (!root || !cfg) {
        cJSON_Delete(root);
        cJSON_Delete(cfg);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    cJSON_AddItemToObject(root, "config", cfg);
    return send_json_response(req, root);
}

esp_err_t brightness_config_post_handler(httpd_req_t *req) {
    REQUIRE_AUTH(req);

    cJSON *root = receive_json_body(req, BRIGHTNESS_CONFIG_MAX + 512);
    if (!root) {
        return ESP_OK;  /* error already sent */
    }

    /* Accept either the bare config object or {"config": {...}}. */
    cJSON *body = cJSON_GetObjectItemCaseSensitive(root, "config");
    if (!cJSON_IsObject(body)) {
        body = root;
    }
    if (!cJSON_IsObject(body)) {
        cJSON_Delete(root);
        return send_400(req, "Expected a brightness config object");
    }

    char *text = cJSON_PrintUnformatted(body);
    if (!text) {
        cJSON_Delete(root);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    if (strlen(text) + 1 > BRIGHTNESS_CONFIG_MAX) {
        cJSON_free(text);
        cJSON_Delete(root);
        return send_400(req, "Brightness config too large");
    }

    br_config_t cfg;
    if (!br_config_parse(text, &cfg)) {
        cJSON_free(text);
        cJSON_Delete(root);
        return send_400(req, "Invalid brightness config JSON");
    }

    /* Canonicalise the hardware floor into the stored blob so exports and
     * backups show the real minimum, not a stale user value. */
    cfg.min_pct = (uint8_t)auto_brightness_hw_floor();

    char canon[BRIGHTNESS_CONFIG_MAX];
    if (br_config_to_json(&cfg, canon, sizeof(canon)) <= 0) {
        cJSON_free(text);
        cJSON_Delete(root);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    cJSON_free(text);
    cJSON_Delete(root);

    esp_err_t err = app_config_set_brightness(canon);
    if (err != ESP_OK) {
        ESP_LOGW("brightness_api", "persist failed: %s", esp_err_to_name(err));
        return send_400(req, "Could not persist brightness config");
    }

    auto_brightness_reload();
    ESP_LOGI("brightness_api", "brightness config saved (%u bytes)", (unsigned)strlen(canon));

    cJSON *resp = cJSON_CreateObject();
    cJSON *resp_cfg = canonical_config_object();
    if (!resp || !resp_cfg) {
        cJSON_Delete(resp);
        cJSON_Delete(resp_cfg);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    cJSON_AddItemToObject(resp, "config", resp_cfg);
    return send_json_response(req, resp);
}

esp_err_t brightness_auto_get_handler(httpd_req_t *req) {
    REQUIRE_AUTH(req);
    cJSON *root = status_object();
    if (!root) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    return send_json_response(req, root);
}

esp_err_t brightness_auto_test_post_handler(httpd_req_t *req) {
    REQUIRE_AUTH(req);
    (void)auto_brightness_test_apply();
    cJSON *root = status_object();
    if (!root) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    return send_json_response(req, root);
}

esp_err_t brightness_auto_resume_post_handler(httpd_req_t *req) {
    REQUIRE_AUTH(req);
    auto_brightness_resume();
    cJSON *root = status_object();
    if (!root) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    return send_json_response(req, root);
}
