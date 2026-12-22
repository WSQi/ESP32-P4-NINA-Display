/**
 * @file ha_dashboard.c
 * @brief Home Assistant dashboard schema, grid validation and domain mapping.
 *
 * Pure C + cJSON: no ESP-IDF, no LVGL, no network. See ha_dashboard.h for the
 * schema contract. The same code runs in the firmware and in the host tests.
 */

#include "ha_dashboard.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ── Static domain table ─────────────────────────────────────────────── */

static const ha_domain_info_t s_domains[] = {
    { HA_DOMAIN_UNKNOWN, "unknown", HA_CAP_READ_ONLY, "gauge", "", "", "" },
    { HA_DOMAIN_LIGHT, "light", HA_CAP_TOGGLE | HA_CAP_BRIGHTNESS,
      "light", "toggle", "turn_on", "turn_off" },
    { HA_DOMAIN_SWITCH, "switch", HA_CAP_TOGGLE,
      "switch", "toggle", "turn_on", "turn_off" },
    { HA_DOMAIN_INPUT_BOOLEAN, "input_boolean", HA_CAP_TOGGLE,
      "switch", "toggle", "turn_on", "turn_off" },
    { HA_DOMAIN_BUTTON, "button", HA_CAP_PRESS,
      "button", "press", "", "" },
    { HA_DOMAIN_CLIMATE, "climate",
      HA_CAP_TOGGLE | HA_CAP_TEMPERATURE | HA_CAP_HVAC_MODE,
      "thermostat", "toggle", "turn_on", "turn_off" },
    { HA_DOMAIN_FAN, "fan", HA_CAP_TOGGLE | HA_CAP_SPEED,
      "fan", "toggle", "turn_on", "turn_off" },
    { HA_DOMAIN_HUMIDIFIER, "humidifier", HA_CAP_TOGGLE | HA_CAP_HUMIDITY,
      "droplet", "toggle", "turn_on", "turn_off" },
    { HA_DOMAIN_WATER_HEATER, "water_heater",
      HA_CAP_TOGGLE | HA_CAP_TEMPERATURE | HA_CAP_HVAC_MODE,
      "thermostat", "toggle", "turn_on", "turn_off" },
    { HA_DOMAIN_COVER, "cover", HA_CAP_OPEN_CLOSE_STOP | HA_CAP_POSITION,
      "blinds", "", "open_cover", "close_cover" },
    { HA_DOMAIN_ALARM, "alarm_control_panel", HA_CAP_ALARM_ARM,
      "shield", "", "alarm_arm_away", "alarm_disarm" },
    { HA_DOMAIN_MEDIA_PLAYER, "media_player", HA_CAP_MEDIA_TRANSPORT,
      "music", "media_play_pause", "", "" },
    { HA_DOMAIN_VACUUM, "vacuum", HA_CAP_VACUUM_ACTIONS,
      "robot", "start", "", "" },
    { HA_DOMAIN_LAWN_MOWER, "lawn_mower", HA_CAP_MOWER_ACTIONS,
      "mower", "start_mowing", "", "" },
    { HA_DOMAIN_SENSOR, "sensor", HA_CAP_READ_ONLY,
      "gauge", "", "", "" },
    { HA_DOMAIN_BINARY_SENSOR, "binary_sensor", HA_CAP_READ_ONLY,
      "gauge", "", "", "" },
    { HA_DOMAIN_WEATHER, "weather", HA_CAP_READ_ONLY,
      "weather", "", "", "" },
    { HA_DOMAIN_CAMERA, "camera", HA_CAP_CAMERA,
      "camera", "", "", "" },
    { HA_DOMAIN_IMAGE, "image", HA_CAP_CAMERA,
      "camera", "", "", "" },
    { HA_DOMAIN_NUMBER, "number", HA_CAP_NUMBER,
      "tune", "set_value", "", "" },
    { HA_DOMAIN_SELECT, "select", HA_CAP_SELECT,
      "list", "select_option", "", "" },
    { HA_DOMAIN_DATETIME, "datetime", HA_CAP_DATETIME,
      "calendar", "set_datetime", "", "" },
    { HA_DOMAIN_LOCK, "lock", HA_CAP_LOCK,
      "lock", "unlock", "unlock", "lock" },
    { HA_DOMAIN_CALENDAR, "calendar", HA_CAP_CALENDAR | HA_CAP_READ_ONLY,
      "calendar", "", "", "" },
    { HA_DOMAIN_ENERGY, "energy", HA_CAP_READ_ONLY | HA_CAP_HISTORY,
      "bolt", "", "", "" },
    { HA_DOMAIN_POWER_FLOW, "power_flow", HA_CAP_READ_ONLY,
      "flow", "", "", "" },
    { HA_DOMAIN_FOLDER, "folder", HA_CAP_PRESS,
      "folder", "", "", "" },
};

#define DOMAIN_COUNT ((int)(sizeof(s_domains) / sizeof(s_domains[0])))

/* ── Small helpers ───────────────────────────────────────────────────── */

static void set_err(char *err, size_t err_len, const char *msg)
{
    if (err && err_len) {
        snprintf(err, err_len, "%s", msg ? msg : "invalid layout");
    }
}

static const cJSON *obj_item(const cJSON *o, const char *key)
{
    return cJSON_GetObjectItem(o, key);
}

static bool json_string(const cJSON *o, const char *key, char *out, size_t out_len)
{
    const cJSON *j = obj_item(o, key);
    if (!cJSON_IsString(j) || !j->valuestring) {
        return false;
    }
    snprintf(out, out_len, "%s", j->valuestring);
    return true;
}

static int json_int(const cJSON *o, const char *key, int fallback)
{
    const cJSON *j = obj_item(o, key);
    return cJSON_IsNumber(j) ? j->valueint : fallback;
}

static int clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static double json_number(const cJSON *o, const char *key, bool *ok)
{
    const cJSON *j = obj_item(o, key);
    if (cJSON_IsNumber(j)) {
        if (ok) *ok = true;
        return j->valuedouble;
    }
    if (cJSON_IsString(j) && j->valuestring) {
        char *end = NULL;
        double v = strtod(j->valuestring, &end);
        if (end && end != j->valuestring) {
            if (ok) *ok = true;
            return v;
        }
    }
    if (ok) *ok = false;
    return 0.0;
}

static bool json_scalar_string(const cJSON *o, const char *key, char *out, size_t out_len)
{
    const cJSON *j = obj_item(o, key);
    if (!j) return false;
    if (cJSON_IsString(j) && j->valuestring) {
        snprintf(out, out_len, "%s", j->valuestring);
        return true;
    }
    if (cJSON_IsNumber(j)) {
        snprintf(out, out_len, "%.6g", j->valuedouble);
        return true;
    }
    if (cJSON_IsBool(j)) {
        snprintf(out, out_len, "%s", cJSON_IsTrue(j) ? "true" : "false");
        return true;
    }
    return false;
}

static bool parse_color(const char *s, uint32_t *out)
{
    if (!s || !*s) return false;
    const char *p = s;
    if (*p == '#') p++;
    if (strlen(p) != 6) return false;
    char *end = NULL;
    unsigned long v = strtoul(p, &end, 16);
    if (!end || *end != '\0') return false;
    *out = (uint32_t)v & 0xFFFFFFu;
    return true;
}

static uint8_t parse_display_mode(const char *s)
{
    if (!s || !*s) return 0;
    if (strcasecmp(s, "value") == 0) return 1;
    if (strcasecmp(s, "bar") == 0) return 2;
    if (strcasecmp(s, "gauge") == 0 || strcasecmp(s, "ring") == 0 ||
        strcasecmp(s, "arc") == 0) return 3;
    if (strcasecmp(s, "graph") == 0 || strcasecmp(s, "history") == 0) return 4;
    return 0; /* auto */
}

static uint8_t parse_popup_mode(const char *s)
{
    if (!s || !*s) return 0;
    if (strcasecmp(s, "long") == 0 || strcasecmp(s, "long_press") == 0) return 1;
    if (strcasecmp(s, "tap") == 0) return 2;
    if (strcasecmp(s, "never") == 0 || strcasecmp(s, "off") == 0) return 3;
    return 0;
}

static void lower_copy(char *dst, size_t dst_len, const char *src)
{
    if (!dst || dst_len == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t i = 0;
    for (; src[i] && i + 1 < dst_len; i++) {
        dst[i] = (char)tolower((unsigned char)src[i]);
    }
    dst[i] = '\0';
}

static bool state_is_unavailable(const char *s)
{
    return !s || !*s || strcasecmp(s, "unavailable") == 0 || strcasecmp(s, "unknown") == 0;
}

static bool state_is_on(const char *s)
{
    return s && (strcasecmp(s, "on") == 0 || strcasecmp(s, "open") == 0 ||
                 strcasecmp(s, "home") == 0 || strcasecmp(s, "cleaning") == 0 ||
                 strcasecmp(s, "mowing") == 0 || strcasecmp(s, "playing") == 0);
}

static void fmt_num(double v, char *out, size_t out_len, int decimals)
{
    if (decimals < 0) decimals = 0;
    if (decimals > 3) decimals = 3;
    double rounded = round(v);
    if (fabs(v - rounded) < 0.0001) {
        snprintf(out, out_len, "%.0f", v);
    } else {
        snprintf(out, out_len, "%.*f", decimals, v);
    }
}

static bool parse_number_full(const char *raw, double *out)
{
    if (!raw) return false;
    while (*raw == ' ' || *raw == '\t') raw++;
    if (!*raw) return false;
    char *end = NULL;
    double v = strtod(raw, &end);
    if (!end || end == raw) return false;
    while (*end == ' ' || *end == '\t') end++;
    if (*end != '\0' || !isfinite(v)) return false;
    if (out) *out = v;
    return true;
}

bool ha_state_to_number(const char *raw, float *out)
{
    double v = 0.0;
    if (!parse_number_full(raw, &v)) return false;
    if (out) *out = (float)v;
    return true;
}

/* Parse a datetime/date/time state or attribute into view fields. Accepts
 * "YYYY-MM-DD[ T]HH:MM[:SS]", "YYYY-MM-DD", "HH:MM[:SS]" and ISO strings with
 * a trailing timezone. */
static void parse_datetime_text(const char *raw, ha_entity_view_t *view)
{
    if (!raw || !view) return;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    /* Date-first forms: YYYY-MM-DD[T ]HH:MM[:SS] or YYYY-MM-DD. */
    if (strlen(raw) >= 10 && raw[4] == '-' && raw[7] == '-') {
        if (sscanf(raw, "%d-%d-%d", &y, &mo, &d) == 3) {
            view->has_date = true;
            view->year = y; view->month = mo; view->day = d;
            const char *sep = raw + 10;
            while (*sep == ' ' || *sep == 'T' || *sep == 't') sep++;
            if (sscanf(sep, "%d:%d:%d", &h, &mi, &se) == 3 ||
                sscanf(sep, "%d:%d", &h, &mi) == 2) {
                view->has_time = true;
                view->hour = h; view->minute = mi; view->second = se;
            }
            return;
        }
    }
    /* Time-first forms: HH:MM[:SS]. */
    if (sscanf(raw, "%d:%d:%d", &h, &mi, &se) == 3 ||
        sscanf(raw, "%d:%d", &h, &mi) == 2) {
        view->has_time = true;
        view->hour = h; view->minute = mi; view->second = se;
    }
}

static void format_datetime_view(const ha_entity_view_t *v, char *out, size_t out_len)
{
    if (v->has_date && v->has_time) {
        snprintf(out, out_len, "%04d-%02d-%02d %02d:%02d",
                 v->year, v->month, v->day, v->hour, v->minute);
    } else if (v->has_date) {
        snprintf(out, out_len, "%04d-%02d-%02d", v->year, v->month, v->day);
    } else if (v->has_time) {
        snprintf(out, out_len, "%02d:%02d", v->hour, v->minute);
    } else {
        snprintf(out, out_len, "--");
    }
}

static bool parse_iso_naive(const char *iso, ha_entity_view_t *scratch, bool *all_day)
{
    ha_entity_view_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    if (!iso || !iso[0]) return false;
    /* Date-only event. */
    if (strlen(iso) == 10 && iso[4] == '-' && iso[7] == '-') {
        parse_datetime_text(iso, &tmp);
        if (!tmp.has_date) return false;
        if (scratch) *scratch = tmp;
        if (all_day) *all_day = true;
        return true;
    }
    parse_datetime_text(iso, &tmp);
    if (!tmp.has_date) return false;
    if (scratch) *scratch = tmp;
    if (all_day) *all_day = false;
    return true;
}

/* ── Public domain helpers ───────────────────────────────────────────── */

const ha_domain_info_t *ha_domain_info(ha_domain_t domain)
{
    for (int i = 0; i < DOMAIN_COUNT; i++) {
        if (s_domains[i].domain == domain) return &s_domains[i];
    }
    return &s_domains[0];
}

ha_domain_t ha_domain_from_entity(const char *entity_id)
{
    if (!entity_id) return HA_DOMAIN_UNKNOWN;
    const char *dot = strchr(entity_id, '.');
    if (!dot || dot == entity_id) return HA_DOMAIN_UNKNOWN;
    size_t len = (size_t)(dot - entity_id);
    if (len == 12 && strncmp(entity_id, "input_number", 12) == 0) return HA_DOMAIN_NUMBER;
    if (len == 12 && strncmp(entity_id, "input_select", 12) == 0) return HA_DOMAIN_SELECT;
    if (len == 14 && strncmp(entity_id, "input_datetime", 14) == 0) return HA_DOMAIN_DATETIME;
    if ((len == 4 && strncmp(entity_id, "time", 4) == 0) ||
        (len == 4 && strncmp(entity_id, "date", 4) == 0) ||
        (len == 8 && strncmp(entity_id, "datetime", 8) == 0)) return HA_DOMAIN_DATETIME;
    for (int i = 1; i < DOMAIN_COUNT; i++) {
        if (strlen(s_domains[i].name) == len &&
            strncmp(s_domains[i].name, entity_id, len) == 0) {
            return s_domains[i].domain;
        }
    }
    return HA_DOMAIN_UNKNOWN;
}

const char *ha_domain_name(ha_domain_t domain)
{
    return ha_domain_info(domain)->name;
}

const char *ha_icon_for_domain(ha_domain_t domain)
{
    return ha_domain_info(domain)->icon;
}

bool ha_tile_size_supported(int w, int h)
{
    return (w == 1 && h == 1) || (w == 2 && h == 1) ||
           (w == 1 && h == 2) || (w == 2 && h == 2);
}

bool ha_tile_size_supported_for(ha_domain_t domain, int w, int h)
{
    /* The 4x2 "hero" card is a media-player layout only. Other domains keep
     * the four generic sizes so the generic renderer is never asked to fill a
     * shape it has no design for. */
    if (w == 4 && h == 2) return domain == HA_DOMAIN_MEDIA_PLAYER;
    return ha_tile_size_supported(w, h);
}

void ha_humanize_state(const char *raw, char *out, size_t out_len)
{
    if (!out || out_len == 0) return;
    if (!raw || !*raw) {
        snprintf(out, out_len, "Unknown");
        return;
    }
    size_t oi = 0;
    bool first = true;
    for (size_t i = 0; raw[i] && oi + 1 < out_len; i++) {
        char c = raw[i];
        if (c == '_' || c == '-') {
            out[oi++] = ' ';
        } else if (first) {
            out[oi++] = (char)toupper((unsigned char)c);
            first = false;
        } else {
            out[oi++] = (char)tolower((unsigned char)c);
        }
    }
    out[oi] = '\0';
}

void ha_label_from_entity(const char *entity_id, char *out, size_t out_len)
{
    if (!out || out_len == 0) return;
    if (!entity_id || !*entity_id) {
        snprintf(out, out_len, "Tile");
        return;
    }
    const char *name = strchr(entity_id, '.');
    name = name ? name + 1 : entity_id;
    size_t oi = 0;
    bool cap_next = true;
    for (size_t i = 0; name[i] && oi + 1 < out_len; i++) {
        char c = name[i];
        if (c == '_' || c == '-') {
            if (oi > 0 && out[oi - 1] != ' ') out[oi++] = ' ';
            cap_next = true;
        } else if (cap_next) {
            out[oi++] = (char)toupper((unsigned char)c);
            cap_next = false;
        } else {
            out[oi++] = c;
        }
    }
    while (oi > 0 && out[oi - 1] == ' ') oi--;
    out[oi] = '\0';
    if (oi == 0) snprintf(out, out_len, "Tile");
}

/* ── Grid ────────────────────────────────────────────────────────────── */

static bool rect_overlap(int ax, int ay, int aw, int ah,
                         int bx, int by, int bw, int bh)
{
    return ax < bx + bw && bx < ax + aw && ay < by + bh && by < ay + ah;
}

bool ha_dashboard_can_place(const ha_dashboard_t *layout, int page, int skip_index,
                            int x, int y, int w, int h)
{
    if (!layout) return false;
    /* Generic sizes plus the media_player-only 4x2 hero card. */
    if (!ha_tile_size_supported(w, h) && !(w == 4 && h == 2)) return false;
    if (page < 0 || page >= HA_DASH_MAX_PAGES) return false;
    if (x < 0 || y < 0) return false;
    if (x + w > HA_DASH_GRID_COLS || y + h > HA_DASH_GRID_ROWS) return false;
    for (int i = 0; i < layout->count; i++) {
        if (i == skip_index) continue;
        const ha_tile_cfg_t *t = &layout->tiles[i];
        if (t->page != page) continue;
        if (rect_overlap(x, y, w, h, t->x, t->y, t->w, t->h)) return false;
    }
    return true;
}

bool ha_dashboard_find_free(const ha_dashboard_t *layout, int page, int skip_index,
                            int w, int h, int *x_out, int *y_out)
{
    if (!layout) return false;
    if (!ha_tile_size_supported(w, h) && !(w == 4 && h == 2)) return false;
    for (int y = 0; y + h <= HA_DASH_GRID_ROWS; y++) {
        for (int x = 0; x + w <= HA_DASH_GRID_COLS; x++) {
            if (ha_dashboard_can_place(layout, page, skip_index, x, y, w, h)) {
                if (x_out) *x_out = x;
                if (y_out) *y_out = y;
                return true;
            }
        }
    }
    return false;
}

/* ── Validation ──────────────────────────────────────────────────────── */

static bool id_exists(const ha_dashboard_t *layout, const char *id, int skip)
{
    for (int i = 0; i < layout->count; i++) {
        if (i != skip && strcmp(layout->tiles[i].id, id) == 0) return true;
    }
    return false;
}

static void ensure_unique_id(ha_dashboard_t *layout, int index)
{
    ha_tile_cfg_t *t = &layout->tiles[index];
    if (t->id[0] != '\0' && !id_exists(layout, t->id, index)) return;
    for (int n = 1; n < 1000; n++) {
        char candidate[HA_DASH_ID_LEN];
        snprintf(candidate, sizeof(candidate), "t%d", n);
        if (!id_exists(layout, candidate, index)) {
            snprintf(t->id, sizeof(t->id), "%s", candidate);
            return;
        }
    }
    snprintf(t->id, sizeof(t->id), "t%d", index + 1);
}

int ha_dashboard_validate(ha_dashboard_t *layout, char *err, size_t err_len)
{
    if (!layout) {
        set_err(err, err_len, "layout is null");
        return 1;
    }
    layout->version = HA_DASH_SCHEMA_VERSION;
    layout->cols = HA_DASH_GRID_COLS;
    layout->rows = HA_DASH_GRID_ROWS;
    if (layout->page_count < 1) layout->page_count = 1;
    if (layout->page_count > HA_DASH_MAX_PAGES) layout->page_count = HA_DASH_MAX_PAGES;
    if (layout->default_page >= layout->page_count) layout->default_page = 0;

    if (layout->count < 0 || layout->count > HA_DASH_MAX_TILES) {
        set_err(err, err_len, "too many tiles");
        return 2;
    }

    for (int i = 0; i < layout->count; i++) {
        ha_tile_cfg_t *t = &layout->tiles[i];
        if (t->page >= layout->page_count) t->page = 0;
        t->entity_id[HA_DASH_ENTITY_LEN - 1] = '\0';
        t->label[HA_DASH_LABEL_LEN - 1] = '\0';
        t->icon[HA_DASH_ICON_LEN - 1] = '\0';
        t->unit[HA_DASH_UNIT_LEN - 1] = '\0';
        t->attribute[HA_DASH_ATTR_LEN - 1] = '\0';
        t->type[HA_DASH_TYPE_LEN - 1] = '\0';
        for (int a = 0; a < 3; a++) t->aux[a][HA_DASH_AUX_LEN - 1] = '\0';
        for (int r = 0; r < t->rule_count && r < HA_RULE_MAX; r++) {
            t->rules[r].state[HA_RULE_STATE_LEN - 1] = '\0';
            t->rules[r].icon[HA_DASH_ICON_LEN - 1] = '\0';
        }
        if (t->rule_count > HA_RULE_MAX) t->rule_count = HA_RULE_MAX;
        if (t->display_mode > 4) t->display_mode = 0;
        if (t->popup_mode > 3) t->popup_mode = 0;
        if (t->has_decimals && t->decimals > 3) t->decimals = 3;

        if (t->entity_id[0] != '\0' && !strchr(t->entity_id, '.')) {
            set_err(err, err_len, "entity_id must be domain.object");
            return 3;
        }
        ha_domain_t derived = ha_domain_from_entity(t->entity_id);
        if (strcasecmp(t->type, "energy") == 0) derived = HA_DOMAIN_ENERGY;
        else if (strcasecmp(t->type, "power_flow") == 0) derived = HA_DOMAIN_POWER_FLOW;
        else if (strcasecmp(t->type, "folder") == 0) derived = HA_DOMAIN_FOLDER;
        t->domain = derived;
        ensure_unique_id(layout, i);

        if (t->label[0] == '\0') {
            if (t->entity_id[0]) ha_label_from_entity(t->entity_id, t->label, sizeof(t->label));
            else if (t->domain == HA_DOMAIN_FOLDER) snprintf(t->label, sizeof(t->label), "Folder");
            else snprintf(t->label, sizeof(t->label), "Tile %d", i + 1);
        }
        if (t->icon[0] == '\0') {
            snprintf(t->icon, sizeof(t->icon), "%s", ha_icon_for_domain(t->domain));
        }
        if (t->w == 0) t->w = 1;
        if (t->h == 0) t->h = 1;
        if (!ha_tile_size_supported_for(t->domain, t->w, t->h)) {
            set_err(err, err_len,
                    "tile size must be 1x1, 2x1, 1x2 or 2x2 (4x2 for media_player)");
            return 4;
        }
        if (t->x + t->w > HA_DASH_GRID_COLS || t->y + t->h > HA_DASH_GRID_ROWS) {
            set_err(err, err_len, "tile outside the 4x4 grid");
            return 5;
        }
        for (int j = 0; j < i; j++) {
            const ha_tile_cfg_t *o = &layout->tiles[j];
            if (o->page != t->page) continue;
            if (rect_overlap(t->x, t->y, t->w, t->h, o->x, o->y, o->w, o->h)) {
                set_err(err, err_len, "tiles overlap");
                return 6;
            }
        }
    }
    return 0;
}

/* ── Parse ───────────────────────────────────────────────────────────── */

static void init_layout(ha_dashboard_t *out)
{
    memset(out, 0, sizeof(*out));
    out->version = HA_DASH_SCHEMA_VERSION;
    out->cols = HA_DASH_GRID_COLS;
    out->rows = HA_DASH_GRID_ROWS;
    out->page_count = 1;
    out->default_page = 0;
}

static int parse_new_tiles(const cJSON *root, ha_dashboard_t *out,
                           char *err, size_t err_len)
{
    const cJSON *tiles = cJSON_GetObjectItem(root, "tiles");
    if (!cJSON_IsArray(tiles)) {
        set_err(err, err_len, "tiles array missing");
        return 3;
    }
    int n = cJSON_GetArraySize(tiles);
    if (n > HA_DASH_MAX_TILES) {
        set_err(err, err_len, "too many tiles");
        return 2;
    }
    out->page_count = (uint8_t)clampi(json_int(root, "pages", 1), 1, HA_DASH_MAX_PAGES);
    out->default_page = (uint8_t)clampi(json_int(root, "default_page", 0), 0,
                                        out->page_count - 1);
    out->count = 0;
    const cJSON *tile = NULL;
    cJSON_ArrayForEach(tile, tiles) {
        if (!cJSON_IsObject(tile)) continue;
        if (out->count >= HA_DASH_MAX_TILES) break;
        ha_tile_cfg_t *t = &out->tiles[out->count++];
        json_string(tile, "id", t->id, sizeof(t->id));
        json_string(tile, "entity_id", t->entity_id, sizeof(t->entity_id));
        json_string(tile, "label", t->label, sizeof(t->label));
        json_string(tile, "icon", t->icon, sizeof(t->icon));
        json_string(tile, "unit", t->unit, sizeof(t->unit));
        json_string(tile, "attribute", t->attribute, sizeof(t->attribute));
        t->x = (uint8_t)json_int(tile, "x", 0);
        t->y = (uint8_t)json_int(tile, "y", 0);
        t->w = (uint8_t)json_int(tile, "w", 1);
        t->h = (uint8_t)json_int(tile, "h", 1);
        t->page = (uint8_t)clampi(json_int(tile, "page", 0), 0, out->page_count - 1);
        char color[HA_DASH_COLOR_LEN + 1] = {0};
        if (json_string(tile, "color", color, sizeof(color)) && parse_color(color, &t->accent)) {
            t->has_accent = true;
        }
        char bg[HA_DASH_COLOR_LEN + 1] = {0};
        if (json_string(tile, "bg", bg, sizeof(bg)) && parse_color(bg, &t->bg)) {
            t->has_bg = true;
        }
        json_string(tile, "type", t->type, sizeof(t->type));
        const cJSON *aux = cJSON_GetObjectItem(tile, "aux");
        if (cJSON_IsArray(aux)) {
            for (int a = 0; a < 3; a++) {
                const cJSON *v = cJSON_GetArrayItem(aux, a);
                if (cJSON_IsString(v) && v->valuestring) {
                    snprintf(t->aux[a], sizeof(t->aux[a]), "%s", v->valuestring);
                }
            }
        }
        char mode_s[16] = {0};
        if (json_string(tile, "display", mode_s, sizeof(mode_s))) {
            t->display_mode = parse_display_mode(mode_s);
        } else if (obj_item(tile, "display_mode")) {
            t->display_mode = (uint8_t)clampi(json_int(tile, "display_mode", 0), 0, 4);
        }
        if (json_string(tile, "popup", mode_s, sizeof(mode_s))) {
            t->popup_mode = parse_popup_mode(mode_s);
        } else if (obj_item(tile, "popup_mode")) {
            t->popup_mode = (uint8_t)clampi(json_int(tile, "popup_mode", 0), 0, 3);
        }
        if (obj_item(tile, "decimals")) {
            t->has_decimals = true;
            t->decimals = (uint8_t)clampi(json_int(tile, "decimals", 0), 0, 3);
        }
        const cJSON *rules = cJSON_GetObjectItem(tile, "rules");
        if (cJSON_IsArray(rules)) {
            const cJSON *rj = NULL;
            cJSON_ArrayForEach(rj, rules) {
                if (!cJSON_IsObject(rj) || t->rule_count >= HA_RULE_MAX) continue;
                ha_tile_rule_t *r = &t->rules[t->rule_count];
                json_string(rj, "state", r->state, sizeof(r->state));
                json_string(rj, "icon", r->icon, sizeof(r->icon));
                bool ok = false;
                double v = json_number(rj, "above", &ok);
                if (ok) { r->has_above = true; r->above = (float)v; }
                v = json_number(rj, "below", &ok);
                if (ok) { r->has_below = true; r->below = (float)v; }
                char rc[HA_DASH_COLOR_LEN + 1] = {0};
                if (json_string(rj, "color", rc, sizeof(rc)) && parse_color(rc, &r->color)) {
                    r->has_color = true;
                }
                if (r->state[0] || r->has_above || r->has_below || r->has_color || r->icon[0]) {
                    t->rule_count++;
                }
            }
        }
    }
    return 0;
}

static int parse_legacy_rows(const cJSON *root, ha_dashboard_t *out,
                             char *err, size_t err_len)
{
    const cJSON *rows = cJSON_GetObjectItem(root, "rows");
    if (!cJSON_IsArray(rows)) {
        set_err(err, err_len, "rows array missing");
        return 3;
    }
    out->count = 0;
    const cJSON *row = NULL;
    cJSON_ArrayForEach(row, rows) {
        if (!cJSON_IsArray(row)) continue;
        const cJSON *tile = NULL;
        cJSON_ArrayForEach(tile, row) {
            if (!cJSON_IsObject(tile)) continue;
            if (out->count >= HA_DASH_MAX_TILES) break;
            ha_tile_cfg_t *t = &out->tiles[out->count];
            int x = out->count % HA_DASH_GRID_COLS;
            int y = out->count / HA_DASH_GRID_COLS;
            t->x = (uint8_t)x;
            t->y = (uint8_t)y;
            t->w = 1;
            t->h = 1;
            json_string(tile, "entity_id", t->entity_id, sizeof(t->entity_id));
            json_string(tile, "label", t->label, sizeof(t->label));
            json_string(tile, "unit", t->unit, sizeof(t->unit));
            /* Legacy attr "state" means the entity's main state. */
            char attr[HA_DASH_ATTR_LEN] = {0};
            if (json_string(tile, "attr", attr, sizeof(attr)) &&
                strcasecmp(attr, "state") != 0) {
                snprintf(t->attribute, sizeof(t->attribute), "%s", attr);
            }
            out->count++;
        }
    }
    return 0;
}

int ha_dashboard_parse(const char *json, ha_dashboard_t *out,
                       char *err, size_t err_len)
{
    if (!out) {
        set_err(err, err_len, "layout is null");
        return 1;
    }
    init_layout(out);
    if (!json || !*json) {
        return 0;   /* empty layout is valid */
    }

    cJSON *root = cJSON_Parse(json);
    if (!root) {
        set_err(err, err_len, "invalid JSON");
        return 3;
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        set_err(err, err_len, "layout must be an object");
        return 3;
    }

    int rc;
    const cJSON *tiles = cJSON_GetObjectItem(root, "tiles");
    if (cJSON_IsArray(tiles)) {
        rc = parse_new_tiles(root, out, err, err_len);
    } else {
        rc = parse_legacy_rows(root, out, err, err_len);
    }
    cJSON_Delete(root);
    if (rc != 0) return rc;

    rc = ha_dashboard_validate(out, err, err_len);
    return rc;
}

/* ── Serialize ───────────────────────────────────────────────────────── */

bool ha_dashboard_serialize(const ha_dashboard_t *layout, char *out, size_t out_len)
{
    if (!layout || !out || out_len == 0) return false;

    /* The validated copy is ~7.6 KB: heap-allocate it so callers on the HTTP
     * or main tasks never blow their small stacks. */
    ha_dashboard_t *copy = (ha_dashboard_t *)malloc(sizeof(*copy));
    if (!copy) return false;
    *copy = *layout;
    char err[64];
    if (ha_dashboard_validate(copy, err, sizeof(err)) != 0) {
        free(copy);
        return false;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) { free(copy); return false; }
    cJSON_AddNumberToObject(root, "version", HA_DASH_SCHEMA_VERSION);
    cJSON_AddNumberToObject(root, "cols", HA_DASH_GRID_COLS);
    cJSON_AddNumberToObject(root, "rows", HA_DASH_GRID_ROWS);
    cJSON_AddNumberToObject(root, "pages", copy->page_count ? copy->page_count : 1);
    cJSON_AddNumberToObject(root, "default_page",
                            copy->default_page < copy->page_count ? copy->default_page : 0);
    cJSON *tiles = cJSON_AddArrayToObject(root, "tiles");
    if (!tiles) { cJSON_Delete(root); free(copy); return false; }

    for (int i = 0; i < copy->count; i++) {
        const ha_tile_cfg_t *t = &copy->tiles[i];
        cJSON *j = cJSON_CreateObject();
        if (!j) { cJSON_Delete(root); free(copy); return false; }
        cJSON_AddStringToObject(j, "id", t->id);
        cJSON_AddStringToObject(j, "entity_id", t->entity_id);
        cJSON_AddStringToObject(j, "label", t->label);
        if (t->icon[0]) cJSON_AddStringToObject(j, "icon", t->icon);
        if (t->unit[0]) cJSON_AddStringToObject(j, "unit", t->unit);
        if (t->attribute[0]) cJSON_AddStringToObject(j, "attribute", t->attribute);
        cJSON_AddNumberToObject(j, "x", t->x);
        cJSON_AddNumberToObject(j, "y", t->y);
        cJSON_AddNumberToObject(j, "w", t->w);
        cJSON_AddNumberToObject(j, "h", t->h);
        if (t->page) cJSON_AddNumberToObject(j, "page", t->page);
        if (t->has_accent) {
            char color[10];
            snprintf(color, sizeof(color), "#%06x", (unsigned)(t->accent & 0xFFFFFFu));
            cJSON_AddStringToObject(j, "color", color);
        }
        if (t->has_bg) {
            char bg[10];
            snprintf(bg, sizeof(bg), "#%06x", (unsigned)(t->bg & 0xFFFFFFu));
            cJSON_AddStringToObject(j, "bg", bg);
        }
        if (t->type[0]) cJSON_AddStringToObject(j, "type", t->type);
        if (t->aux[0][0] || t->aux[1][0] || t->aux[2][0]) {
            cJSON *aux = cJSON_AddArrayToObject(j, "aux");
            if (aux) {
                for (int a = 0; a < 3; a++) {
                    cJSON_AddItemToArray(aux, cJSON_CreateString(t->aux[a]));
                }
            }
        }
        if (t->display_mode) {
            static const char *const dm[] = {"auto","value","bar","gauge","graph"};
            cJSON_AddStringToObject(j, "display", dm[t->display_mode <= 4 ? t->display_mode : 0]);
        }
        if (t->popup_mode) {
            static const char *const pm[] = {"default","long","tap","never"};
            cJSON_AddStringToObject(j, "popup", pm[t->popup_mode <= 3 ? t->popup_mode : 0]);
        }
        if (t->has_decimals) cJSON_AddNumberToObject(j, "decimals", t->decimals);
        if (t->rule_count) {
            cJSON *rules = cJSON_AddArrayToObject(j, "rules");
            if (rules) {
                for (int r = 0; r < t->rule_count && r < HA_RULE_MAX; r++) {
                    const ha_tile_rule_t *rule = &t->rules[r];
                    cJSON *rj = cJSON_CreateObject();
                    if (!rj) continue;
                    if (rule->state[0]) cJSON_AddStringToObject(rj, "state", rule->state);
                    if (rule->has_above) cJSON_AddNumberToObject(rj, "above", rule->above);
                    if (rule->has_below) cJSON_AddNumberToObject(rj, "below", rule->below);
                    if (rule->has_color) {
                        char rc[10];
                        snprintf(rc, sizeof(rc), "#%06x", (unsigned)(rule->color & 0xFFFFFFu));
                        cJSON_AddStringToObject(rj, "color", rc);
                    }
                    if (rule->icon[0]) cJSON_AddStringToObject(rj, "icon", rule->icon);
                    cJSON_AddItemToArray(rules, rj);
                }
            }
        }
        cJSON_AddItemToArray(tiles, j);
    }

    bool ok = cJSON_PrintPreallocated(root, out, (int)out_len, 0);
    cJSON_Delete(root);
    free(copy);
    return ok;
}

/* ── Entity → view ───────────────────────────────────────────────────── */

static double attr_number(const cJSON *attrs, const char *key, bool *ok)
{
    if (!cJSON_IsObject(attrs)) {
        if (ok) *ok = false;
        return 0.0;
    }
    return json_number(attrs, key, ok);
}

static bool attr_string(const cJSON *attrs, const char *key, char *out, size_t out_len)
{
    if (!cJSON_IsObject(attrs)) return false;
    return json_scalar_string(attrs, key, out, out_len);
}

static void set_secondary_temp(char *out, size_t out_len, const char *mode,
                               bool has_target, double target, const char *unit)
{
    char human[32];
    ha_humanize_state(mode, human, sizeof(human));
    if (has_target) {
        char tbuf[24];
        fmt_num(target, tbuf, sizeof(tbuf), 1);
        snprintf(out, out_len, "%s - %s%s", human, tbuf, unit ? unit : "");
    } else {
        snprintf(out, out_len, "%s", human);
    }
}

void ha_domain_apply_entity(const ha_tile_cfg_t *cfg, const cJSON *entity,
                            ha_entity_view_t *view)
{
    if (!view) return;
    memset(view, 0, sizeof(*view));

    ha_domain_t domain = cfg ? cfg->domain : HA_DOMAIN_UNKNOWN;
    if (domain == HA_DOMAIN_UNKNOWN && cfg) {
        domain = ha_domain_from_entity(cfg->entity_id);
    }
    const ha_domain_info_t *info = ha_domain_info(domain);
    snprintf(view->icon, sizeof(view->icon), "%s",
             (cfg && cfg->icon[0]) ? cfg->icon : info->icon);

    if (!entity) {
        snprintf(view->value, sizeof(view->value), "--");
        return;
    }

    char raw_state[48] = {0};
    if (!json_string(entity, "state", raw_state, sizeof(raw_state))) {
        snprintf(view->value, sizeof(view->value), "--");
        return;
    }
    lower_copy(view->state, sizeof(view->state), raw_state);
    bool unavailable = state_is_unavailable(raw_state);
    /* A button's state is its last-press timestamp and is legitimately
     * "unknown" on a fresh entity; it is still pressable. */
    if (domain == HA_DOMAIN_BUTTON && strcasecmp(raw_state, "unavailable") != 0) {
        unavailable = false;
    }
    view->available = !unavailable;

    const cJSON *attrs = cJSON_GetObjectItem(entity, "attributes");

    /* Effective unit: tile override wins, then the entity's own unit. */
    char unit[HA_DASH_UNIT_LEN] = {0};
    if (cfg && cfg->unit[0]) {
        snprintf(unit, sizeof(unit), "%s", cfg->unit);
    } else {
        attr_string(attrs, "unit_of_measurement", unit, sizeof(unit));
    }

    if (unavailable) {
        snprintf(view->value, sizeof(view->value), "--");
        snprintf(view->secondary, sizeof(view->secondary), "Unavailable");
        if (unit[0]) snprintf(view->unit, sizeof(view->unit), "%s", unit);
        return;
    }

    bool have_num = false;
    double num = 0.0;

    switch (domain) {
    case HA_DOMAIN_LIGHT: {
        view->on = state_is_on(raw_state);
        snprintf(view->value, sizeof(view->value), "%s", view->on ? "On" : "Off");
        bool has_b = false;
        double b = attr_number(attrs, "brightness", &has_b);
        view->supports_brightness = has_b;
        if (has_b) {
            view->percent = (int)lround(b * 100.0 / 255.0);
            if (view->percent < 0) view->percent = 0;
            if (view->percent > 100) view->percent = 100;
        } else if (view->on) {
            view->percent = 100;
        }
        if (view->supports_brightness) {
            snprintf(view->secondary, sizeof(view->secondary), "Brightness %d%%", view->percent);
        }
        const cJSON *cmodes = cJSON_GetObjectItem(attrs, "supported_color_modes");
        if (cJSON_IsArray(cmodes)) {
            const cJSON *cm = NULL;
            cJSON_ArrayForEach(cm, cmodes) {
                if (!cJSON_IsString(cm) || !cm->valuestring) continue;
                if (strcasecmp(cm->valuestring, "color_temp") == 0 ||
                    strcasecmp(cm->valuestring, "color_temp_kelvin") == 0) {
                    view->supports_color_temp = true;
                }
            }
        }
        bool has_ct = false;
        double ct = attr_number(attrs, "color_temp_kelvin", &has_ct);
        if (!has_ct) {
            double mireds = attr_number(attrs, "color_temp", &has_ct);
            if (has_ct && mireds > 0) ct = 1000000.0 / mireds;
        }
        if (has_ct) view->supports_color_temp = true;
        bool has_min = false, has_max = false;
        double mn = attr_number(attrs, "min_color_temp_kelvin", &has_min);
        double mx = attr_number(attrs, "max_color_temp_kelvin", &has_max);
        if (!has_min) {
            double mireds = attr_number(attrs, "min_color_temp", &has_min);
            if (has_min && mireds > 0) mn = 1000000.0 / mireds;
        }
        if (!has_max) {
            double mireds = attr_number(attrs, "max_color_temp", &has_max);
            if (has_max && mireds > 0) mx = 1000000.0 / mireds;
        }
        if (view->supports_color_temp) {
            view->color_temp = (float)(has_ct ? ct : 3000.0);
            view->min_color_temp = (float)(has_min ? mn : 2000.0);
            view->max_color_temp = (float)(has_max ? mx : 6500.0);
            if (view->min_color_temp <= 0) view->min_color_temp = 2000.0f;
            if (view->max_color_temp <= view->min_color_temp) view->max_color_temp = 6500.0f;
            if (view->color_temp < view->min_color_temp) view->color_temp = view->min_color_temp;
            if (view->color_temp > view->max_color_temp) view->color_temp = view->max_color_temp;
        }
        break;
    }
    case HA_DOMAIN_SWITCH:
    case HA_DOMAIN_INPUT_BOOLEAN:
        view->on = state_is_on(raw_state);
        snprintf(view->value, sizeof(view->value), "%s", view->on ? "On" : "Off");
        ha_humanize_state(raw_state, view->secondary, sizeof(view->secondary));
        break;
    case HA_DOMAIN_BUTTON:
        snprintf(view->value, sizeof(view->value), "Press");
        if (strcasecmp(raw_state, "unknown") != 0) {
            ha_humanize_state(raw_state, view->secondary, sizeof(view->secondary));
        }
        break;
    case HA_DOMAIN_CLIMATE: {
        bool has_cur = false, has_tgt = false;
        double cur = attr_number(attrs, "current_temperature", &has_cur);
        double tgt = attr_number(attrs, "temperature", &has_tgt);
        char temp_unit[16] = {0};
        attr_string(attrs, "temperature_unit", temp_unit, sizeof(temp_unit));
        if (temp_unit[0]) snprintf(unit, sizeof(unit), "%s", temp_unit);
        if (has_cur) {
            fmt_num(cur, view->value, sizeof(view->value), 1);
            view->number = (float)cur;
        } else {
            ha_humanize_state(raw_state, view->value, sizeof(view->value));
        }
        view->supports_temperature = has_tgt;
        view->supports_mode = true;
        if (has_tgt) view->target = (float)tgt;
        set_secondary_temp(view->secondary, sizeof(view->secondary), raw_state,
                           has_tgt, tgt, unit);
        const cJSON *hm = cJSON_GetObjectItem(attrs, "hvac_modes");
        if (cJSON_IsArray(hm)) {
            const cJSON *m = NULL;
            cJSON_ArrayForEach(m, hm) {
                if (view->mode_count >= HA_VIEW_MODES_MAX) break;
                if (!cJSON_IsString(m) || !m->valuestring || !m->valuestring[0]) continue;
                snprintf(view->modes[view->mode_count], HA_VIEW_MODE_LEN, "%s", m->valuestring);
                view->mode_count++;
            }
        }
        break;
    }
    case HA_DOMAIN_FAN: {
        view->on = state_is_on(raw_state);
        snprintf(view->value, sizeof(view->value), "%s", view->on ? "On" : "Off");
        bool has_pct = false;
        double pct = attr_number(attrs, "percentage", &has_pct);
        view->supports_speed = has_pct;
        if (has_pct) {
            view->percent = (int)lround(pct);
            snprintf(view->secondary, sizeof(view->secondary), "Speed %d%%", view->percent);
        }
        break;
    }
    case HA_DOMAIN_HUMIDIFIER: {
        view->on = state_is_on(raw_state);
        snprintf(view->value, sizeof(view->value), "%s", view->on ? "On" : "Off");
        bool has_h = false;
        double h = attr_number(attrs, "humidity", &has_h);
        view->supports_humidity = has_h;
        if (has_h) {
            view->target = (float)h;
            view->percent = (int)lround(h);
            snprintf(view->secondary, sizeof(view->secondary), "Target %d%%", view->percent);
        }
        break;
    }
    case HA_DOMAIN_WATER_HEATER: {
        bool has_cur = false, has_tgt = false;
        double cur = attr_number(attrs, "current_temperature", &has_cur);
        double tgt = attr_number(attrs, "temperature", &has_tgt);
        char temp_unit[16] = {0};
        attr_string(attrs, "temperature_unit", temp_unit, sizeof(temp_unit));
        if (temp_unit[0]) snprintf(unit, sizeof(unit), "%s", temp_unit);
        if (has_cur) {
            fmt_num(cur, view->value, sizeof(view->value), 1);
            view->number = (float)cur;
        } else {
            ha_humanize_state(raw_state, view->value, sizeof(view->value));
        }
        view->supports_temperature = has_tgt;
        view->supports_mode = true;
        if (has_tgt) view->target = (float)tgt;
        set_secondary_temp(view->secondary, sizeof(view->secondary), raw_state,
                           has_tgt, tgt, unit);
        break;
    }
    case HA_DOMAIN_COVER: {
        ha_humanize_state(raw_state, view->value, sizeof(view->value));
        bool has_pos = false;
        double pos = attr_number(attrs, "current_position", &has_pos);
        view->supports_position = has_pos;
        if (has_pos) {
            view->percent = (int)lround(pos);
            if (view->percent < 0) view->percent = 0;
            if (view->percent > 100) view->percent = 100;
            snprintf(view->secondary, sizeof(view->secondary), "%d%% open", view->percent);
        }
        bool has_tilt = false;
        double tilt = attr_number(attrs, "current_tilt_position", &has_tilt);
        view->supports_tilt = has_tilt;
        if (has_tilt) {
            if (tilt < 0) tilt = 0;
            if (tilt > 100) tilt = 100;
            view->tilt = (float)tilt;
        }
        break;
    }
    case HA_DOMAIN_ALARM:
        ha_humanize_state(raw_state, view->value, sizeof(view->value));
        /* "armed_*" is the meaningful on-state for an alarm panel; a stray
         * state_is_on() check would treat every armed mode as off. */
        view->on = (strncasecmp(raw_state, "armed", 5) == 0) ||
                   strcasecmp(raw_state, "triggered") == 0 ||
                   strcasecmp(raw_state, "pending") == 0 ||
                   strcasecmp(raw_state, "arming") == 0;
        attr_string(attrs, "changed_by", view->secondary, sizeof(view->secondary));
        break;
    case HA_DOMAIN_MEDIA_PLAYER: {
        ha_humanize_state(raw_state, view->value, sizeof(view->value));
        view->on = strcasecmp(raw_state, "playing") == 0;
        if (!attr_string(attrs, "media_title", view->secondary, sizeof(view->secondary))) {
            if (!attr_string(attrs, "app_name", view->secondary, sizeof(view->secondary))) {
                attr_string(attrs, "media_artist", view->secondary, sizeof(view->secondary));
            }
        }
        if (!attr_string(attrs, "media_artist", view->media_artist,
                         sizeof(view->media_artist))) {
            if (!attr_string(attrs, "app_name", view->media_artist,
                             sizeof(view->media_artist))) {
                attr_string(attrs, "media_channel", view->media_artist,
                            sizeof(view->media_artist));
            }
        }
        attr_string(attrs, "source", view->media_source, sizeof(view->media_source));
        attr_string(attrs, "entity_picture", view->media_picture,
                    sizeof(view->media_picture));

        view->media_source_count = 0;
        const cJSON *sources = cJSON_GetObjectItem(attrs, "source_list");
        if (cJSON_IsArray(sources)) {
            const cJSON *src = NULL;
            cJSON_ArrayForEach(src, sources) {
                if (view->media_source_count >= HA_MEDIA_MAX_SOURCES) break;
                if (!cJSON_IsString(src) || !src->valuestring || !src->valuestring[0]) {
                    continue;
                }
                snprintf(view->media_sources[view->media_source_count],
                         HA_MEDIA_SOURCE_LEN, "%s", src->valuestring);
                view->media_source_count++;
            }
        }

        bool has_pos = false, has_dur = false;
        double pos = attr_number(attrs, "media_position", &has_pos);
        double dur = attr_number(attrs, "media_duration", &has_dur);
        if (has_pos && pos >= 0) view->media_position_s = (int)lround(pos);
        if (has_dur && dur >= 0) view->media_duration_s = (int)lround(dur);

        bool has_vol = false;
        double vol = attr_number(attrs, "volume_level", &has_vol);
        view->supports_volume = has_vol;
        if (has_vol) {
            if (vol < 0) vol = 0;
            if (vol > 1) vol = 1;
            view->volume = (float)vol;
            view->percent = (int)lround(vol * 100.0);
        }
        break;
    }
    case HA_DOMAIN_VACUUM:
    case HA_DOMAIN_LAWN_MOWER: {
        ha_humanize_state(raw_state, view->value, sizeof(view->value));
        view->on = state_is_on(raw_state);
        bool has_bat = false;
        double bat = attr_number(attrs, "battery_level", &has_bat);
        if (has_bat) {
            view->percent = (int)lround(bat);
            snprintf(view->secondary, sizeof(view->secondary), "Battery %d%%", view->percent);
        } else {
            char fan[24] = {0};
            if (attr_string(attrs, "fan_speed", fan, sizeof(fan))) {
                snprintf(view->secondary, sizeof(view->secondary), "%s", fan);
            }
        }
        break;
    }
    case HA_DOMAIN_WEATHER: {
        bool has_t = false;
        double t = attr_number(attrs, "temperature", &has_t);
        char temp_unit[16] = {0};
        attr_string(attrs, "temperature_unit", temp_unit, sizeof(temp_unit));
        if (temp_unit[0]) snprintf(unit, sizeof(unit), "%s", temp_unit);
        if (has_t) {
            fmt_num(t, view->value, sizeof(view->value), 1);
            view->number = (float)t;
        } else {
            snprintf(view->value, sizeof(view->value), "--");
        }
        ha_humanize_state(raw_state, view->secondary, sizeof(view->secondary));
        bool has_h = false, has_w = false, has_p = false;
        double hum = attr_number(attrs, "humidity", &has_h);
        double wind = attr_number(attrs, "wind_speed", &has_w);
        double pres = attr_number(attrs, "pressure", &has_p);
        view->has_humidity = has_h; view->humidity = (float)hum;
        view->has_wind = has_w; view->wind_speed = (float)wind;
        view->has_pressure = has_p; view->pressure = (float)pres;
        break;
    }
    case HA_DOMAIN_BINARY_SENSOR:
        view->on = state_is_on(raw_state);
        snprintf(view->value, sizeof(view->value), "%s", view->on ? "On" : "Off");
        {
            char dc[24] = {0};
            if (attr_string(attrs, "device_class", dc, sizeof(dc))) {
                ha_humanize_state(dc, view->secondary, sizeof(view->secondary));
            }
        }
        break;
    case HA_DOMAIN_CAMERA:
    case HA_DOMAIN_IMAGE:
        snprintf(view->value, sizeof(view->value), "Snapshot");
        break;
    case HA_DOMAIN_NUMBER: {
        double nv = 0.0;
        have_num = parse_number_full(raw_state, &nv);
        num = nv;
        if (have_num) {
            view->number = (float)nv;
            if (cfg && cfg->has_decimals) {
                fmt_num(nv, view->value, sizeof(view->value), cfg->decimals);
            } else {
                snprintf(view->value, sizeof(view->value), "%.5g", nv);
            }
        } else {
            snprintf(view->value, sizeof(view->value), "%s", raw_state);
        }
        bool has_min = false, has_max = false, has_step = false;
        double mn = attr_number(attrs, "min", &has_min);
        double mx = attr_number(attrs, "max", &has_max);
        double st = attr_number(attrs, "step", &has_step);
        view->has_range = has_min || has_max;
        view->min_val = has_min ? (float)mn : 0.0f;
        view->max_val = has_max ? (float)mx : (view->min_val + 100.0f);
        view->step = (has_step && st > 0) ? (float)st : 1.0f;
        if (has_min && has_max) {
            char a[16], b[16];
            fmt_num(mn, a, sizeof(a), 1);
            fmt_num(mx, b, sizeof(b), 1);
            snprintf(view->secondary, sizeof(view->secondary), "%s - %s", a, b);
        }
        break;
    }
    case HA_DOMAIN_SELECT: {
        ha_humanize_state(raw_state, view->value, sizeof(view->value));
        const cJSON *opts = cJSON_GetObjectItem(attrs, "options");
        if (cJSON_IsArray(opts)) {
            const cJSON *o = NULL;
            cJSON_ArrayForEach(o, opts) {
                if (view->option_count >= HA_VIEW_MAX_OPTIONS) break;
                if (!cJSON_IsString(o) || !o->valuestring || !o->valuestring[0]) continue;
                snprintf(view->options[view->option_count], HA_VIEW_OPTION_LEN, "%s",
                         o->valuestring);
                view->option_count++;
            }
        }
        snprintf(view->secondary, sizeof(view->secondary), "Select");
        break;
    }
    case HA_DOMAIN_DATETIME: {
        bool has_date = false, has_time = false;
        if (cJSON_IsTrue(cJSON_GetObjectItem(attrs, "has_date"))) has_date = true;
        if (cJSON_IsTrue(cJSON_GetObjectItem(attrs, "has_time"))) has_time = true;
        const char *prefix = cfg ? cfg->entity_id : "";
        if (strncasecmp(prefix, "time.", 5) == 0) { has_time = true; has_date = false; }
        else if (strncasecmp(prefix, "date.", 5) == 0) { has_date = true; has_time = false; }
        parse_datetime_text(raw_state, view);
        if (has_date) view->has_date = true;
        if (has_time) view->has_time = true;
        if (!view->has_date && !view->has_time) {
            bool okd_y = false, okd_m = false, okd_d = false;
            bool okt_h = false, okt_m = false, okt_s = false;
            double y = attr_number(attrs, "year", &okd_y);
            double mo = attr_number(attrs, "month", &okd_m);
            double d = attr_number(attrs, "day", &okd_d);
            double h = attr_number(attrs, "hour", &okt_h);
            double mi = attr_number(attrs, "minute", &okt_m);
            double se = attr_number(attrs, "second", &okt_s);
            if (okd_y && okd_m && okd_d) {
                view->has_date = true;
                view->year = (int)y; view->month = (int)mo; view->day = (int)d;
                view->has_time = true;
                view->hour = (int)h; view->minute = (int)mi; view->second = (int)se;
            }
        }
        format_datetime_view(view, view->value, sizeof(view->value));
        snprintf(view->secondary, sizeof(view->secondary), "Schedule");
        break;
    }
    case HA_DOMAIN_LOCK: {
        view->on = (strcasecmp(raw_state, "locked") == 0 ||
                    strcasecmp(raw_state, "locking") == 0);
        if (strcasecmp(raw_state, "jammed") == 0) view->on = true;
        ha_humanize_state(raw_state, view->value, sizeof(view->value));
        attr_string(attrs, "changed_by", view->secondary, sizeof(view->secondary));
        break;
    }
    case HA_DOMAIN_CALENDAR: {
        snprintf(view->value, sizeof(view->value), "No events");
        snprintf(view->secondary, sizeof(view->secondary), "Calendar");
        break;
    }
    case HA_DOMAIN_ENERGY:
    case HA_DOMAIN_POWER_FLOW: {
        double nv = 0.0;
        have_num = parse_number_full(raw_state, &nv);
        num = nv;
        if (have_num) {
            view->number = (float)nv;
            if (cfg && cfg->has_decimals) {
                fmt_num(nv, view->value, sizeof(view->value), cfg->decimals);
            } else {
                snprintf(view->value, sizeof(view->value), "%s", raw_state);
            }
            view->on = nv > 0.0;
        } else {
            snprintf(view->value, sizeof(view->value), "%s", raw_state);
        }
        snprintf(view->secondary, sizeof(view->secondary), "%s",
                 domain == HA_DOMAIN_ENERGY ? "Energy" : "Power");
        break;
    }
    case HA_DOMAIN_FOLDER:
        snprintf(view->value, sizeof(view->value), "Open");
        snprintf(view->secondary, sizeof(view->secondary), "Folder");
        break;
    case HA_DOMAIN_SENSOR:
    case HA_DOMAIN_UNKNOWN:
    default: {
        double nv = 0.0;
        have_num = parse_number_full(raw_state, &nv);
        num = nv;
        if (have_num) {
            view->number = (float)nv;
            if (cfg && cfg->has_decimals) {
                fmt_num(nv, view->value, sizeof(view->value), cfg->decimals);
            } else {
                snprintf(view->value, sizeof(view->value), "%s", raw_state);
            }
        } else {
            snprintf(view->value, sizeof(view->value), "%s", raw_state);
        }
        break;
    }
    }

    /* Optional attribute override: read attributes.<name> as the primary value.
     * This is additive; controls still use state. */
    if (cfg && cfg->attribute[0] && strcasecmp(cfg->attribute, "state") != 0) {
        char alt[64] = {0};
        if (attr_string(attrs, cfg->attribute, alt, sizeof(alt))) {
            if (state_is_unavailable(alt)) {
                snprintf(view->value, sizeof(view->value), "--");
            } else {
                snprintf(view->value, sizeof(view->value), "%s", alt);
                char alt_unit_key[HA_DASH_ATTR_LEN + 8];
                snprintf(alt_unit_key, sizeof(alt_unit_key), "%s_unit", cfg->attribute);
                char alt_unit[16] = {0};
                if (attr_string(attrs, alt_unit_key, alt_unit, sizeof(alt_unit))) {
                    snprintf(unit, sizeof(unit), "%s", alt_unit);
                }
                char *end = NULL;
                double v = strtod(alt, &end);
                if (end && end != alt) view->number = (float)v;
            }
        }
    }

    if (unit[0]) snprintf(view->unit, sizeof(view->unit), "%s", unit);
}

/* ── Rules, history, calendar, status parsers ────────────────────────── */

bool ha_tile_rules_apply(const ha_tile_cfg_t *cfg, const ha_entity_view_t *view,
                         bool *has_color, uint32_t *color,
                         char *icon, size_t icon_len)
{
    if (!cfg || !view) return false;
    if (has_color) *has_color = false;
    if (icon && icon_len) icon[0] = '\0';
    if (!view->available) return false;

    float num = view->number;
    bool have_num = ha_state_to_number(view->value, &num);
    if (!have_num) have_num = ha_state_to_number(view->state, &num);
    for (int i = 0; i < cfg->rule_count && i < HA_RULE_MAX; i++) {
        const ha_tile_rule_t *r = &cfg->rules[i];
        if (!r->state[0] && !r->has_above && !r->has_below &&
            !r->has_color && !r->icon[0]) continue;
        bool match = true;
        if (r->state[0]) {
            const char *want = r->state;
            if (strcasecmp(want, "on") == 0 || strcasecmp(want, "true") == 0) {
                if (!view->on) match = false;
            } else if (strcasecmp(want, "off") == 0 || strcasecmp(want, "false") == 0) {
                if (view->on) match = false;
            } else if (strcasecmp(view->state, want) != 0) {
                match = false;
            }
        }
        if (r->has_above || r->has_below) {
            if (!have_num) match = false;
            if (r->has_above && !(num > r->above)) match = false;
            if (r->has_below && !(num < r->below)) match = false;
        }
        if (!match) continue;
        if (r->has_color) {
            if (has_color) *has_color = true;
            if (color) *color = r->color;
        }
        if (r->icon[0] && icon && icon_len) {
            snprintf(icon, icon_len, "%s", r->icon);
        }
        return true;
    }
    return false;
}

static void append_series_point(const cJSON *arr, bool binary, float *vals, int *count, int cap)
{
    if (!cJSON_IsArray(arr) || !vals || !count || cap <= 0) return;
    /* Collect numeric samples from this series, then downsample to cap. */
    float raw[128];
    int n = 0;
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (!cJSON_IsObject(item) || n >= (int)(sizeof(raw) / sizeof(raw[0]))) continue;
        const cJSON *st = cJSON_GetObjectItem(item, "state");
        if (!cJSON_IsString(st) || !st->valuestring) continue;
        double v = 0.0;
        if (binary) {
            if (state_is_on(st->valuestring)) v = 1.0;
            else if (strcasecmp(st->valuestring, "off") == 0) v = 0.0;
            else continue;
        } else if (!parse_number_full(st->valuestring, &v)) {
            continue;
        }
        raw[n++] = (float)v;
    }
    if (n <= 0) return;
    if (n <= cap) {
        for (int i = 0; i < n && *count < cap; i++) vals[(*count)++] = raw[i];
        return;
    }
    /* Keep the shape but sample evenly across the whole window. */
    for (int i = 0; i < cap && *count < cap; i++) {
        int idx = (int)((int64_t)i * (n - 1) / (cap - 1));
        vals[(*count)++] = raw[idx];
    }
}

int ha_history_parse(const char *json, bool binary, float *out, int max_points)
{
    if (!json || !json[0] || !out || max_points <= 0) return 0;
    cJSON *root = cJSON_Parse(json);
    if (!root) return 0;
    int count = 0;
    if (cJSON_IsArray(root)) {
        /* /api/history/period returns [[{state,...},...], ...] (one series per
         * entity). Take the first non-empty series. */
        const cJSON *series = NULL;
        cJSON_ArrayForEach(series, root) {
            if (!cJSON_IsArray(series)) continue;
            int before = count;
            append_series_point(series, binary, out, &count, max_points);
            if (count > before) break;
        }
    }
    cJSON_Delete(root);
    return count;
}

int ha_calendar_parse(const char *json, ha_entity_view_t *view)
{
    if (!json || !json[0] || !view) return 0;
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return 0;
    }
    view->calendar_count = 0;
    const cJSON *ev = NULL;
    cJSON_ArrayForEach(ev, root) {
        if (view->calendar_count >= HA_CAL_EVENTS_MAX) break;
        if (!cJSON_IsObject(ev)) continue;
        char summary[HA_CAL_TITLE_LEN] = {0};
        if (!json_string(ev, "summary", summary, sizeof(summary)) || !summary[0]) continue;
        const cJSON *start = cJSON_GetObjectItem(ev, "start");
        char when[HA_CAL_WHEN_LEN] = {0};
        bool all_day = false;
        if (cJSON_IsObject(start)) {
            char dt[40] = {0}, d[24] = {0};
            if (json_string(start, "dateTime", dt, sizeof(dt))) {
                ha_entity_view_t tmp;
                memset(&tmp, 0, sizeof(tmp));
                if (parse_iso_naive(dt, &tmp, &all_day)) {
                    snprintf(when, sizeof(when), "%02d:%02d", tmp.hour, tmp.minute);
                }
            } else if (json_string(start, "date", d, sizeof(d))) {
                if (parse_iso_naive(d, NULL, &all_day)) {
                    snprintf(when, sizeof(when), "All day");
                }
            }
        }
        if (!when[0]) snprintf(when, sizeof(when), "Upcoming");
        uint8_t idx = view->calendar_count++;
        snprintf(view->calendar_titles[idx], HA_CAL_TITLE_LEN, "%s", summary);
        snprintf(view->calendar_when[idx], HA_CAL_WHEN_LEN, "%s", when);
    }
    cJSON_Delete(root);
    if (view->calendar_count > 0) {
        snprintf(view->value, sizeof(view->value), "%s", view->calendar_when[0]);
        snprintf(view->secondary, sizeof(view->secondary), "%s", view->calendar_titles[0]);
        view->available = true;
    } else {
        snprintf(view->value, sizeof(view->value), "No events");
        snprintf(view->secondary, sizeof(view->secondary), "Calendar");
    }
    return view->calendar_count;
}

int ha_status_parse(const char *json, ha_status_t *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!json || !json[0]) return 0;
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return 0;
    }
    const cJSON *notes = cJSON_GetObjectItem(root, "notes");
    if (cJSON_IsArray(notes)) {
        const cJSON *n = NULL;
        cJSON_ArrayForEach(n, notes) {
            if (out->note_count >= HA_STATUS_MAX_NOTES) break;
            if (!cJSON_IsObject(n)) continue;
            char title[HA_NOTE_TITLE_LEN] = {0}, msg[HA_NOTE_MSG_LEN] = {0};
            if (!json_string(n, "title", title, sizeof(title))) continue;
            json_string(n, "message", msg, sizeof(msg));
            ha_note_t *dst = &out->notes[out->note_count++];
            snprintf(dst->title, sizeof(dst->title), "%s", title);
            snprintf(dst->message, sizeof(dst->message), "%s", msg);
        }
    }
    const cJSON *timers = cJSON_GetObjectItem(root, "timers");
    if (cJSON_IsArray(timers)) {
        const cJSON *t = NULL;
        cJSON_ArrayForEach(t, timers) {
            if (out->timer_count >= HA_STATUS_MAX_TIMERS) break;
            if (!cJSON_IsObject(t)) continue;
            char name[HA_TIMER_NAME_LEN] = {0}, state[HA_TIMER_STATE_LEN] = {0};
            if (!json_string(t, "name", name, sizeof(name))) continue;
            json_string(t, "state", state, sizeof(state));
            ha_timer_t *dst = &out->timers[out->timer_count++];
            snprintf(dst->name, sizeof(dst->name), "%s", name);
            snprintf(dst->state, sizeof(dst->state), "%s", state);
            json_string(t, "finishes", dst->finishes_at, sizeof(dst->finishes_at));
            json_string(t, "entity_id", dst->entity_id, sizeof(dst->entity_id));
        }
    }
    cJSON_Delete(root);
    return out->note_count + out->timer_count;
}

// =============================================================================
// Local Spotify-capable players (on-demand HA template)
// =============================================================================

int ha_local_media_parse(const char *json, ha_local_media_t *out, int max_count) {
    if (!json || !json[0] || !out || max_count <= 0) {
        return 0;
    }
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return 0;
    }

    int count = 0;
    const cJSON *row = NULL;
    cJSON_ArrayForEach(row, root) {
        if (count >= max_count) break;
        if (!cJSON_IsArray(row)) continue;
        const cJSON *id = cJSON_GetArrayItem(row, 0);
        const cJSON *name = cJSON_GetArrayItem(row, 1);
        const cJSON *platform = cJSON_GetArrayItem(row, 2);
        if (!cJSON_IsString(id) || !id->valuestring || !id->valuestring[0]) continue;
        if (!cJSON_IsString(name) || !name->valuestring || !name->valuestring[0]) continue;
        if (!cJSON_IsString(platform) || !platform->valuestring ||
            !platform->valuestring[0]) {
            continue;
        }

        ha_local_media_t *e = &out[count];
        memset(e, 0, sizeof(*e));
        snprintf(e->entity_id, sizeof(e->entity_id), "%s", id->valuestring);
        snprintf(e->name, sizeof(e->name), "%s", name->valuestring);
        snprintf(e->platform, sizeof(e->platform), "%s", platform->valuestring);
        count++;
    }

    cJSON_Delete(root);
    return count;
}
