/**
 * @file brightness_rules.c
 * @brief Pure automatic-brightness rule model. See brightness_rules.h.
 */

#include "brightness_rules.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"

/* ── Small JSON helpers ─────────────────────────────────────────────── */

static int obj_int(const cJSON *o, int def, int lo, int hi) {
    if (!cJSON_IsNumber(o)) return def;
    int v = o->valueint;
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

static float obj_float(const cJSON *o, float def, float lo, float hi) {
    if (!cJSON_IsNumber(o)) return def;
    float v = (float)o->valuedouble;
    if (!(v == v)) return def;   /* NaN */
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

static bool obj_bool(const cJSON *o, bool def) {
    if (cJSON_IsBool(o)) return cJSON_IsTrue(o);
    return def;
}

static bool valid_entity(const char *s) {
    if (!s || !s[0]) return false;
    const char *dot = strchr(s, '.');
    if (!dot || dot == s || !dot[1]) return false;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '.')) {
            return false;
        }
    }
    return true;
}

void br_config_defaults(br_config_t *c) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->enabled = false;
    c->min_pct = 47;   /* square 4B safe floor; round panels can lower it */
    c->default_level = 60;
    c->dark_lux = 8.0f;
    c->bright_lux = 40.0f;
    c->stale_s = 300;
    c->override_min = 30;
}

bool br_config_parse(const char *json, br_config_t *out) {
    br_config_t c;
    br_config_defaults(&c);
    if (!out) return false;

    cJSON *root = (json && json[0]) ? cJSON_Parse(json) : NULL;
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        *out = c;
        return false;
    }

    c.enabled = obj_bool(cJSON_GetObjectItemCaseSensitive(root, "enabled"), false);
    c.min_pct = (uint8_t)obj_int(cJSON_GetObjectItemCaseSensitive(root, "min"),
                                 47, 1, 100);
    c.default_level = (uint8_t)obj_int(
        cJSON_GetObjectItemCaseSensitive(root, "default"), 60, 0, 100);

    const cJSON *sensor = cJSON_GetObjectItemCaseSensitive(root, "sensor");
    if (cJSON_IsString(sensor) && sensor->valuestring &&
        valid_entity(sensor->valuestring)) {
        snprintf(c.sensor, sizeof(c.sensor), "%s", sensor->valuestring);
    }

    c.dark_lux = obj_float(cJSON_GetObjectItemCaseSensitive(root, "dark_lux"),
                           8.0f, 0.0f, 100000.0f);
    c.bright_lux = obj_float(cJSON_GetObjectItemCaseSensitive(root, "bright_lux"),
                             40.0f, 0.0f, 100000.0f);
    if (c.bright_lux <= c.dark_lux) {
        c.bright_lux = c.dark_lux + 1.0f;
    }
    c.stale_s = (uint16_t)obj_int(cJSON_GetObjectItemCaseSensitive(root, "stale_s"),
                                  300, 30, 3600);
    /* A manual change always gets at least a minute of protection; 0 would let
     * the scheduler fight the user immediately. */
    c.override_min = (uint16_t)obj_int(
        cJSON_GetObjectItemCaseSensitive(root, "override_min"), 30, 1, 240);

    const cJSON *rules = cJSON_GetObjectItemCaseSensitive(root, "rules");
    if (cJSON_IsArray(rules)) {
        const cJSON *r = NULL;
        cJSON_ArrayForEach(r, rules) {
            if (c.rule_count >= BR_MAX_RULES) break;
            if (!cJSON_IsObject(r)) continue;

            int from = obj_int(cJSON_GetObjectItemCaseSensitive(r, "from"), 0, 0, 1439);
            int to = obj_int(cJSON_GetObjectItemCaseSensitive(r, "to"), 1439, 0, 1440);

            br_rule_t *dst = &c.rules[c.rule_count++];
            dst->on = obj_bool(cJSON_GetObjectItemCaseSensitive(r, "on"), true);
            dst->days = (uint8_t)obj_int(cJSON_GetObjectItemCaseSensitive(r, "days"),
                                         BR_DAYS_ALL, 0, BR_DAYS_ALL);
            dst->from = (uint16_t)from;
            dst->to = (uint16_t)to;
            dst->level = (uint8_t)obj_int(cJSON_GetObjectItemCaseSensitive(r, "level"),
                                          50, 0, 100);
            dst->amb = (uint8_t)obj_int(cJSON_GetObjectItemCaseSensitive(r, "amb"),
                                        BR_AMBIENT_ANY, 0, BR_AMBIENT_DARK);
            dst->prio = (uint8_t)obj_int(cJSON_GetObjectItemCaseSensitive(r, "prio"),
                                         0, 0, 100);
            if (dst->days == 0) dst->days = BR_DAYS_ALL;
        }
    }

    cJSON_Delete(root);
    *out = c;
    return true;
}

int br_config_to_json(const br_config_t *c, char *buf, size_t cap) {
    if (!c || !buf || cap == 0) return 0;
    const br_config_t *src = c;

    cJSON *root = cJSON_CreateObject();
    cJSON *rules = cJSON_CreateArray();
    if (!root || !rules) {
        cJSON_Delete(root);
        cJSON_Delete(rules);
        return 0;
    }

    cJSON_AddNumberToObject(root, "version", 1);
    cJSON_AddBoolToObject(root, "enabled", src->enabled);
    cJSON_AddNumberToObject(root, "min", src->min_pct);
    cJSON_AddNumberToObject(root, "default", src->default_level);
    cJSON_AddStringToObject(root, "sensor", src->sensor);
    cJSON_AddNumberToObject(root, "dark_lux", src->dark_lux);
    cJSON_AddNumberToObject(root, "bright_lux", src->bright_lux);
    cJSON_AddNumberToObject(root, "stale_s", src->stale_s);
    cJSON_AddNumberToObject(root, "override_min", src->override_min);

    int n = src->rule_count;
    if (n > BR_MAX_RULES) n = BR_MAX_RULES;
    for (int i = 0; i < n; i++) {
        const br_rule_t *r = &src->rules[i];
        cJSON *o = cJSON_CreateObject();
        if (!o) break;
        cJSON_AddBoolToObject(o, "on", r->on);
        cJSON_AddNumberToObject(o, "days", r->days ? r->days : BR_DAYS_ALL);
        cJSON_AddNumberToObject(o, "from", r->from);
        cJSON_AddNumberToObject(o, "to", r->to);
        cJSON_AddNumberToObject(o, "level", r->level);
        cJSON_AddNumberToObject(o, "amb", r->amb);
        cJSON_AddNumberToObject(o, "prio", r->prio);
        cJSON_AddItemToArray(rules, o);
    }
    cJSON_AddItemToObject(root, "rules", rules);

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return 0;

    size_t len = strlen(text);
    if (len + 1 > cap) {
        cJSON_free(text);
        return 0;
    }
    memcpy(buf, text, len + 1);
    cJSON_free(text);
    return (int)len;
}

bool br_rule_matches(const br_rule_t *r, int wday, int minutes, br_class_t cls) {
    if (!r || !r->on) return false;
    if (minutes < 0 || minutes >= 1440) return false;

    bool days_all = (r->days == 0 || r->days == BR_DAYS_ALL);
    bool today = days_all || (r->days & BR_DAY_BIT(wday));

    if (r->from == r->to) {
        /* all-day rule */
    } else if (r->from < r->to) {
        if (minutes < r->from || minutes >= r->to) return false;
    } else {
        /* wraps midnight: the day mask belongs to the start day */
        if (minutes >= r->from) {
            /* still the start day */
        } else if (minutes < r->to) {
            int prev_wday = (wday + 6) % 7;
            today = days_all || (r->days & BR_DAY_BIT(prev_wday));
        } else {
            return false;
        }
    }
    if (!today) return false;

    if (r->amb == BR_AMBIENT_BRIGHT) return cls == BR_CLASS_BRIGHT;
    if (r->amb == BR_AMBIENT_DARK)   return cls == BR_CLASS_DARK;
    return true;   /* ANY matches even an unknown class */
}

int br_pick_rule(const br_config_t *c, int wday, int minutes, br_class_t cls) {
    if (!c) return -1;
    int best = -1;
    int best_prio = -1;
    int n = c->rule_count > BR_MAX_RULES ? BR_MAX_RULES : c->rule_count;
    for (int i = 0; i < n; i++) {
        if (!br_rule_matches(&c->rules[i], wday, minutes, cls)) continue;
        if (c->rules[i].prio > best_prio) {
            best = i;
            best_prio = c->rules[i].prio;
        }
    }
    return best;
}

br_class_t br_classify_sensor(const br_config_t *c, float lux, bool sensor_ok,
                              br_class_t prev) {
    if (!c || !sensor_ok || c->sensor[0] == '\0') return BR_CLASS_UNKNOWN;
    if (!(lux == lux)) return prev;   /* NaN */
    if (lux < c->dark_lux) return BR_CLASS_DARK;
    if (lux > c->bright_lux) return BR_CLASS_BRIGHT;
    return prev;
}

br_class_t br_classify_solar(float elevation_deg, br_class_t prev) {
    if (elevation_deg < -6.0f) return BR_CLASS_DARK;
    if (elevation_deg > 0.0f) return BR_CLASS_BRIGHT;
    return prev;
}

int br_apply_floor(const br_config_t *c, int level) {
    if (!c) return 0;
    if (level < 0) level = 0;
    if (level > 100) level = 100;
    int floor = c->min_pct;
    if (floor < 0) floor = 0;
    if (floor > 100) floor = 100;
    return floor + (level * (100 - floor)) / 100;
}
