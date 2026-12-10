#pragma once

/**
 * @file brightness_rules.h
 * @brief Pure automatic-brightness rule model: parse, match, classify, map.
 *
 * No ESP-IDF, FreeRTOS, LVGL or NVS dependencies: the host test suite compiles
 * this module directly (plus cJSON). The runtime glue in auto_brightness.c
 * feeds it the local clock, the solar elevation and the HA light-sensor value,
 * then applies the resulting backlight level.
 *
 * Rule semantics:
 *   - days: bit0 Monday .. bit6 Sunday, 0 = every day.
 *   - from/to: minutes since local midnight. from == to means all day;
 *     from > to wraps midnight (the day mask applies to the START day).
 *   - amb: ANY matches every ambient class, BRIGHT/DARK require the classified
 *     ambient state. An unknown class only matches ANY rules.
 *   - Higher prio wins; a tie goes to the earlier rule in the list.
 *   - With no matching rule the configured default level applies.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BR_MAX_RULES            8
#define BR_ENTITY_LEN           96
#define BR_DAY_ALWAYS           0
#define BR_DAYS_ALL             0x7F
#define BR_DAY_BIT(wday)        (1u << (((wday) + 6) % 7))  /* tm_wday: 0=Sun */

typedef enum {
    BR_AMBIENT_ANY = 0,
    BR_AMBIENT_BRIGHT = 1,
    BR_AMBIENT_DARK = 2,
} br_ambient_t;

typedef enum {
    BR_CLASS_UNKNOWN = -1,
    BR_CLASS_DARK = 0,
    BR_CLASS_BRIGHT = 1,
} br_class_t;

typedef struct {
    bool     on;
    uint8_t  days;      /* BR_DAYS_ALL or bitmask; 0 also treated as all */
    uint16_t from;      /* 0..1439 */
    uint16_t to;        /* 0..1439 */
    uint8_t  level;     /* 0..100 user scale */
    uint8_t  amb;       /* br_ambient_t */
    uint8_t  prio;      /* 0..100, higher wins */
} br_rule_t;

typedef struct {
    bool     enabled;
    uint8_t  min_pct;      /* actual backlight floor, 1..100 */
    uint8_t  default_level;/* 0..100 user scale */
    char     sensor[BR_ENTITY_LEN];  /* HA entity id; "" = solar only */
    float    dark_lux;     /* below this = dark */
    float    bright_lux;   /* above this = bright */
    uint16_t stale_s;      /* sensor sample older than this = unavailable */
    uint16_t override_min; /* manual override window, minutes */
    uint8_t  rule_count;
    br_rule_t rules[BR_MAX_RULES];
} br_config_t;

/** Safe disabled defaults (min 4 so enabling is immediately useful). */
void br_config_defaults(br_config_t *c);

/** Parse canonical (or partial) JSON. Returns false and fills defaults on a
 *  malformed blob; individual out-of-range fields are clamped, bad rules
 *  skipped. Never fails on a missing field. */
bool br_config_parse(const char *json, br_config_t *out);

/** Serialize canonical JSON (<= 3072 bytes). Returns the length written or 0. */
int br_config_to_json(const br_config_t *c, char *buf, size_t cap);

/** One rule vs the local time/day and ambient class. */
bool br_rule_matches(const br_rule_t *r, int wday, int minutes, br_class_t cls);

/** Index of the winning rule, or -1 when none matches. */
int br_pick_rule(const br_config_t *c, int wday, int minutes, br_class_t cls);

/** Ambient class from the HA light sensor, with hysteresis. @p sensor_ok is
 *  false when the entity is missing/unavailable/stale. Returns prev when the
 *  value sits between the thresholds and prev is known. */
br_class_t br_classify_sensor(const br_config_t *c, float lux, bool sensor_ok,
                              br_class_t prev);

/** Fallback ambient class from solar elevation (degrees), with hysteresis.
 *  dark < -6, bright > 0, twilight keeps @p prev. */
br_class_t br_classify_solar(float elevation_deg, br_class_t prev);

/** Map a 0..100 user level through the actual-duty floor: min + level*(100-min)/100. */
int br_apply_floor(const br_config_t *c, int level);

#ifdef __cplusplus
}
#endif
