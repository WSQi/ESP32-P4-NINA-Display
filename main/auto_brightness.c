/**
 * @file auto_brightness.c
 * @brief Runtime automatic-brightness scheduler. See auto_brightness.h.
 *
 * The pure matching lives in brightness_rules.c (host-tested). This file wires
 * it to the clock, the HA light-sensor watch, the solar fallback and the LEDC
 * backlight, and keeps every scheduled change RAM-only.
 */

#include "auto_brightness.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "app_config.h"
#include "bsp/display.h"
#include "driver/ledc.h"
#include "esp_timer.h"
#include "ha_client.h"
#include "sun_pos.h"
#include "tasks.h"

/* The panel's lowest safe actual duty (47% on the 4B square, 20/22% on the
 * round panels). Below it the backlight switches off instead of dimming, so
 * every path uses this floor: manual and automatic alike. */
static int backlight_floor(void) {
    int f = bsp_display_brightness_floor_pct();
    if (f < 1) f = 1;
    if (f > 99) f = 99;
    return f;
}

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static br_config_t s_cfg;          /* parsed blob, guarded by s_mux */
static bool        s_init_done = false;

static br_class_t  s_class = BR_CLASS_UNKNOWN;
static int         s_rule = -1;
static int         s_target_level = -1;
static int         s_applied_actual = -1;
static int64_t     s_override_until_ms = 0;
static int64_t     s_last_eval_ms = 0;
static int64_t     s_last_watch_ms = 0;

static void cfg_copy(br_config_t *out) {
    portENTER_CRITICAL(&s_mux);
    *out = s_cfg;
    portEXIT_CRITICAL(&s_mux);
}

static void state_publish(br_class_t cls, int rule, int level) {
    portENTER_CRITICAL(&s_mux);
    s_class = cls;
    s_rule = rule;
    s_target_level = level;
    portEXIT_CRITICAL(&s_mux);
}

void auto_brightness_init(void) {
    if (s_init_done) return;
    const char *blob = app_config_get_brightness();
    bool have_blob = blob && blob[0] != '\0';
    br_config_t cfg;
    br_config_parse(blob, &cfg);
    /* First boot (no saved rules): start from the panel's safe floor. A saved
     * blob keeps the user's chosen minimum, which the UI warns about. */
    if (!have_blob) cfg.min_pct = (uint8_t)backlight_floor();
    portENTER_CRITICAL(&s_mux);
    s_cfg = cfg;
    s_init_done = true;
    portEXIT_CRITICAL(&s_mux);

    /* Empty clears any previous watch (entity removed from the config). */
    ha_client_set_watch_entity(cfg.sensor);
    /* Evaluate on the next tick, not in the boot path: SNTP may not have set
     * the clock yet. */
}

void auto_brightness_reload(void) {
    const char *blob = app_config_get_brightness();
    bool have_blob = blob && blob[0] != '\0';
    br_config_t cfg;
    br_config_parse(blob, &cfg);
    if (!have_blob) cfg.min_pct = (uint8_t)backlight_floor();
    portENTER_CRITICAL(&s_mux);
    s_cfg = cfg;
    s_init_done = true;
    s_override_until_ms = 0;
    portEXIT_CRITICAL(&s_mux);

    ha_client_set_watch_entity(cfg.sensor);
    if (cfg.sensor[0] && app_config_get()->ha_enabled) {
        s_last_watch_ms = esp_timer_get_time() / 1000;
        ha_client_request_watch();
        ha_poll_burst(10000);
    }

    if (cfg.enabled) {
        s_last_eval_ms = 0;
        /* Apply the newly saved rules immediately; the user just saved them. */
        auto_brightness_test_apply();
    } else {
        /* Auto is off but the editable floor may have changed: re-apply the
         * saved manual brightness through the new floor so the effect is live. */
        nina_set_backlight(app_config_get()->brightness);
    }
}

void nina_set_backlight(int level) {
    br_config_t cfg;
    cfg_copy(&cfg);
    int floor = cfg.min_pct;
    if (floor < 1) floor = backlight_floor();
    if (floor > 100) floor = 100;
    if (level < 0) level = 0;
    if (level > 100) level = 100;

    int actual = floor + (level * (100 - floor)) / 100;
    if (actual < 0) actual = 0;
    if (actual > 100) actual = 100;

    uint32_t duty = (uint32_t)((1023 * actual) / 100);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, CONFIG_BSP_DISPLAY_BRIGHTNESS_LEDC_CH, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, CONFIG_BSP_DISPLAY_BRIGHTNESS_LEDC_CH);

    portENTER_CRITICAL(&s_mux);
    s_applied_actual = actual;
    portEXIT_CRITICAL(&s_mux);
}

void nina_wake_backlight(void) {
    br_config_t cfg;
    cfg_copy(&cfg);
    int level;
    portENTER_CRITICAL(&s_mux);
    level = s_target_level;
    portEXIT_CRITICAL(&s_mux);

    if (!cfg.enabled || level < 0) {
        level = app_config_get()->brightness;
    }
    nina_set_backlight(level);
}

void auto_brightness_note_manual(void) {
    br_config_t cfg;
    cfg_copy(&cfg);
    if (!cfg.enabled || cfg.override_min == 0) return;
    int64_t until = esp_timer_get_time() / 1000 + (int64_t)cfg.override_min * 60000;
    portENTER_CRITICAL(&s_mux);
    if (until > s_override_until_ms) s_override_until_ms = until;
    portEXIT_CRITICAL(&s_mux);
}

/* One evaluation, shared by the tick and by Test now. */
static int evaluate(bool ignore_override) {
    if (!s_init_done) auto_brightness_init();

    br_config_t cfg;
    cfg_copy(&cfg);
    if (!cfg.enabled) {
        state_publish(BR_CLASS_UNKNOWN, -1, -1);
        return -1;
    }

    time_t now_s = time(NULL);
    struct tm tm_now;
    if (now_s < 1700000000 || !localtime_r(&now_s, &tm_now)) {
        return -1;   /* no SNTP yet: leave the manual value alone */
    }

    int64_t now_ms = esp_timer_get_time() / 1000;

    float lux = 0.0f;
    int64_t sample_ms = 0;
    bool sample_ok = false;
    ha_client_get_watch(&lux, &sample_ms, &sample_ok);
    bool sensor_ok = sample_ok && sample_ms > 0 &&
                     (now_ms - sample_ms) < (int64_t)cfg.stale_s * 1000;

    br_class_t cls = br_classify_sensor(&cfg, lux, sensor_ok, s_class);
    if (cls == BR_CLASS_UNKNOWN) {
        const app_config_t *ac = app_config_get();
        if (ac->weather_lat != 0.0f || ac->weather_lon != 0.0f) {
            float elev = sun_elevation_deg(ac->weather_lat, ac->weather_lon,
                                           (uint32_t)now_s);
            cls = br_classify_solar(elev, s_class);
        }
    }

    int minutes = tm_now.tm_hour * 60 + tm_now.tm_min;
    int rule = br_pick_rule(&cfg, tm_now.tm_wday, minutes, cls);
    int level = rule >= 0 ? cfg.rules[rule].level : cfg.default_level;
    int actual = br_apply_floor(&cfg, level);

    portENTER_CRITICAL(&s_mux);
    if (cls != BR_CLASS_UNKNOWN) s_class = cls;
    s_rule = rule;
    s_target_level = level;
    portEXIT_CRITICAL(&s_mux);

    if (screen_asleep) {
        return rule;   /* wake path restores the new target */
    }
    if (!ignore_override) {
        portENTER_CRITICAL(&s_mux);
        bool held = now_ms < s_override_until_ms;
        portEXIT_CRITICAL(&s_mux);
        if (held) return rule;
    }

    int applied;
    portENTER_CRITICAL(&s_mux);
    applied = s_applied_actual;
    portEXIT_CRITICAL(&s_mux);
    if (actual != applied) {
        nina_set_backlight(level);
    }
    return rule;
}

void auto_brightness_tick(void) {
    if (!s_init_done) auto_brightness_init();

    br_config_t cfg;
    cfg_copy(&cfg);
    if (!cfg.enabled) return;

    int64_t now_ms = esp_timer_get_time() / 1000;

    /* Keep the HA light sensor fresh: one tiny fetch per minute, serviced by a
     * short poll burst even when no HA page is visible. */
    if (cfg.sensor[0] && app_config_get()->ha_enabled &&
        app_config_get()->ha_base_url[0] != '\0' &&
        now_ms - s_last_watch_ms >= 60000) {
        s_last_watch_ms = now_ms;
        ha_client_request_watch();
        ha_poll_burst(10000);
    }

    if (now_ms - s_last_eval_ms < 5000) return;
    s_last_eval_ms = now_ms;
    evaluate(false);
}

void auto_brightness_resume(void) {
    portENTER_CRITICAL(&s_mux);
    s_override_until_ms = 0;
    portEXIT_CRITICAL(&s_mux);
    s_last_eval_ms = 0;
    evaluate(true);
}

int auto_brightness_test_apply(void) {
    return evaluate(true);
}

int auto_brightness_hw_floor(void) {
    return backlight_floor();
}

void auto_brightness_copy_config(br_config_t *out) {
    if (!out) return;
    if (!s_init_done) auto_brightness_init();
    cfg_copy(out);
}

void auto_brightness_get_status(auto_brightness_status_t *out) {
    if (!out) return;
    if (!s_init_done) auto_brightness_init();
    memset(out, 0, sizeof(*out));

    char sensor[BR_ENTITY_LEN];
    uint16_t stale_s = 300;
    portENTER_CRITICAL(&s_mux);
    out->enabled = s_cfg.enabled;
    out->class_id = (int)s_class;
    out->active_rule = s_rule;
    out->target_level = s_target_level;
    out->target_actual = s_target_level >= 0 ? br_apply_floor(&s_cfg, s_target_level) : -1;
    out->applied_actual = s_applied_actual;
    int64_t until = s_override_until_ms;
    snprintf(sensor, sizeof(sensor), "%s", s_cfg.sensor);
    stale_s = s_cfg.stale_s;
    portEXIT_CRITICAL(&s_mux);

    int64_t now_ms = esp_timer_get_time() / 1000;
    out->override_remaining_s = until > now_ms ? (int)((until - now_ms + 999) / 1000) : 0;
    out->sleeping = screen_asleep;

    float lux = 0.0f;
    int64_t sample_ms = 0;
    bool ok = false;
    ha_client_get_watch(&lux, &sample_ms, &ok);
    bool fresh = ok && sample_ms > 0 &&
                 (now_ms - sample_ms) < (int64_t)stale_s * 1000;
    out->sensor_valid = sensor[0] != '\0' && fresh;
    out->sensor_lux = out->sensor_valid ? lux : 0.0f;
    out->sensor_age_ms = (sensor[0] != '\0' && ok && sample_ms > 0)
                             ? (now_ms - sample_ms) : -1;
    (void)sensor;
}
