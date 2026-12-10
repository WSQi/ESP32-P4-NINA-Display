/**
 * @file test_brightness_rules.c
 * @brief Host tests for main/brightness_rules.c — rule parsing, time/day
 *        matching, ambient gating, priority and the duty-floor mapping.
 *        Pure C + vendored cJSON; no ESP-IDF/LVGL.
 */

#include "brightness_rules.h"

#include <stdio.h>
#include <string.h>

static int g_fail = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fail++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* tm_wday: 0=Sunday .. 6=Saturday */
#define MON 1
#define TUE 2
#define WED 3

static void test_defaults(void)
{
    br_config_t c;
    br_config_defaults(&c);
    CHECK(!c.enabled);
    CHECK(c.min_pct == 47);
    CHECK(c.default_level == 60);
    CHECK(c.rule_count == 0);
    CHECK(c.sensor[0] == '\0');
    CHECK(c.stale_s == 300);
}

static void test_parse(void)
{
    const char *json =
        "{\"enabled\":true,\"min\":3,\"default\":70,"
        "\"sensor\":\"sensor.bedroom_lux\",\"dark_lux\":5,\"bright_lux\":50,"
        "\"stale_s\":120,\"override_min\":15,"
        "\"rules\":["
        "{\"on\":true,\"days\":127,\"from\":420,\"to\":1380,\"level\":85,\"amb\":1,\"prio\":10},"
        "{\"days\":0,\"from\":1380,\"to\":480,\"level\":2,\"amb\":2,\"prio\":40},"
        "{\"on\":false,\"from\":0,\"to\":1439,\"level\":99,\"prio\":99}]}";
    br_config_t c;
    CHECK(br_config_parse(json, &c));
    CHECK(c.enabled);
    CHECK(c.min_pct == 3);
    CHECK(c.default_level == 70);
    CHECK(strcmp(c.sensor, "sensor.bedroom_lux") == 0);
    CHECK(c.rule_count == 3);
    CHECK(c.rules[0].from == 420 && c.rules[0].to == 1380);
    CHECK(c.rules[0].amb == BR_AMBIENT_BRIGHT);
    CHECK(c.rules[1].days == BR_DAYS_ALL);   /* 0 canonicalised */
    CHECK(c.rules[1].from == 1380 && c.rules[1].to == 480);
    CHECK(c.rules[2].on == false);
    CHECK(c.override_min == 15);

    /* Malformed blob -> defaults, false. */
    br_config_t d;
    CHECK(!br_config_parse("{not json", &d));
    CHECK(!d.enabled);
    CHECK(!br_config_parse("", &d));
    CHECK(!d.enabled);

    /* Bad sensor id is rejected (no dot). */
    CHECK(br_config_parse("{\"sensor\":\"bedroom\"}", &d));
    CHECK(d.sensor[0] == '\0');

    /* bright <= dark is repared. */
    CHECK(br_config_parse("{\"dark_lux\":20,\"bright_lux\":10}", &d));
    CHECK(d.bright_lux > d.dark_lux);

    /* The editable floor is clamped into 1..47. */
    CHECK(br_config_parse("{\"min\":0}", &d));
    CHECK(d.min_pct == 1);
    CHECK(br_config_parse("{\"min\":80}", &d));
    CHECK(d.min_pct == 80);
    CHECK(br_config_parse("{\"min\":120}", &d));
    CHECK(d.min_pct == 100);

    /* A manual override window is never zero. */
    CHECK(br_config_parse("{\"override_min\":0}", &d));
    CHECK(d.override_min == 1);
}

static void test_matching(void)
{
    const char *json =
        "{\"enabled\":true,\"rules\":["
        "{\"days\":127,\"from\":420,\"to\":1380,\"level\":85,\"amb\":1,\"prio\":10},"
        "{\"days\":127,\"from\":1380,\"to\":480,\"level\":2,\"amb\":2,\"prio\":40}]}";
    br_config_t c;
    CHECK(br_config_parse(json, &c));

    /* 08:00 Monday, bright: day rule. */
    CHECK(br_pick_rule(&c, MON, 480, BR_CLASS_BRIGHT) == 0);
    /* Same time but dark: the day rule requires bright. */
    CHECK(br_pick_rule(&c, MON, 480, BR_CLASS_DARK) == -1);
    /* 20:00 (1200): day rule needs bright; no night rule yet. */
    CHECK(br_pick_rule(&c, MON, 1200, BR_CLASS_BRIGHT) == 0);
    CHECK(br_pick_rule(&c, MON, 1200, BR_CLASS_DARK) == -1);
    /* 23:30 (1410) dark: night rule, higher prio. */
    CHECK(br_pick_rule(&c, MON, 1410, BR_CLASS_DARK) == 1);
    /* 23:30 bright: night rule requires dark, day rule ended. */
    CHECK(br_pick_rule(&c, MON, 1410, BR_CLASS_BRIGHT) == -1);
    /* 00:30 Tuesday: night rule wraps; ANY day mask still applies. */
    CHECK(br_pick_rule(&c, TUE, 30, BR_CLASS_DARK) == 1);
    /* Unknown class only matches ANY rules: none here. */
    CHECK(br_pick_rule(&c, TUE, 30, BR_CLASS_UNKNOWN) == -1);

    /* Off rule is ignored. */
    br_config_t off;
    CHECK(br_config_parse("{\"enabled\":true,\"rules\":[{\"on\":false,\"from\":0,\"to\":1440,\"prio\":99}]}", &off));
    CHECK(br_pick_rule(&off, MON, 600, BR_CLASS_BRIGHT) == -1);

    /* from == to is an all-day rule. */
    br_config_t all_day;
    CHECK(br_config_parse("{\"enabled\":true,\"rules\":[{\"days\":127,\"from\":600,\"to\":600,\"level\":30,\"prio\":1}]}", &all_day));
    CHECK(br_pick_rule(&all_day, MON, 0, BR_CLASS_DARK) == 0);
    CHECK(br_pick_rule(&all_day, MON, 1439, BR_CLASS_DARK) == 0);

    /* Priority beats list order. */
    br_config_t prio;
    CHECK(br_config_parse(
        "{\"enabled\":true,\"rules\":["
        "{\"from\":0,\"to\":1440,\"level\":10,\"prio\":5},"
        "{\"from\":0,\"to\":1440,\"level\":90,\"prio\":60}]}", &prio));
    CHECK(br_pick_rule(&prio, MON, 600, BR_CLASS_BRIGHT) == 1);

    /* Same priority: the earlier rule wins. */
    CHECK(br_config_parse(
        "{\"enabled\":true,\"rules\":["
        "{\"from\":0,\"to\":1440,\"level\":10,\"prio\":5},"
        "{\"from\":0,\"to\":1440,\"level\":90,\"prio\":5}]}", &prio));
    CHECK(br_pick_rule(&prio, MON, 600, BR_CLASS_BRIGHT) == 0);
}

static void test_overnight_day_mask(void)
{
    /* Monday-only 23:00-08:00: Tuesday 00:30 still belongs to Monday's window;
     * Wednesday 00:30 does not. */
    br_config_t c;
    CHECK(br_config_parse(
        "{\"enabled\":true,\"rules\":[{\"days\":1,\"from\":1380,\"to\":480,\"level\":2,\"prio\":40}]}",
        &c));
    CHECK(br_pick_rule(&c, MON, 1420, BR_CLASS_DARK) == 0);
    CHECK(br_pick_rule(&c, TUE, 30, BR_CLASS_DARK) == 0);
    CHECK(br_pick_rule(&c, WED, 30, BR_CLASS_DARK) == -1);
    CHECK(br_pick_rule(&c, TUE, 600, BR_CLASS_DARK) == -1);
}

static void test_floor(void)
{
    br_config_t c;
    br_config_defaults(&c);
    c.min_pct = 4;
    CHECK(br_apply_floor(&c, 0) == 4);
    CHECK(br_apply_floor(&c, 1) == 4);
    CHECK(br_apply_floor(&c, 50) == 52);
    CHECK(br_apply_floor(&c, 100) == 100);
    c.min_pct = 0;
    CHECK(br_apply_floor(&c, 0) == 0);
    CHECK(br_apply_floor(&c, 37) == 37);
    CHECK(br_apply_floor(&c, -5) == 0);
    CHECK(br_apply_floor(&c, 150) == 100);
}

static void test_classify(void)
{
    br_config_t c;
    br_config_defaults(&c);
    snprintf(c.sensor, sizeof(c.sensor), "sensor.lux");

    CHECK(br_classify_sensor(&c, 1.0f, true, BR_CLASS_UNKNOWN) == BR_CLASS_DARK);
    CHECK(br_classify_sensor(&c, 100.0f, true, BR_CLASS_UNKNOWN) == BR_CLASS_BRIGHT);
    /* Between thresholds: keep the previous classification. */
    CHECK(br_classify_sensor(&c, 20.0f, true, BR_CLASS_DARK) == BR_CLASS_DARK);
    CHECK(br_classify_sensor(&c, 20.0f, true, BR_CLASS_BRIGHT) == BR_CLASS_BRIGHT);
    CHECK(br_classify_sensor(&c, 20.0f, true, BR_CLASS_UNKNOWN) == BR_CLASS_UNKNOWN);
    /* No sensor / invalid sample. */
    CHECK(br_classify_sensor(&c, 100.0f, false, BR_CLASS_DARK) == BR_CLASS_UNKNOWN);
    c.sensor[0] = '\0';
    CHECK(br_classify_sensor(&c, 1.0f, true, BR_CLASS_BRIGHT) == BR_CLASS_UNKNOWN);

    CHECK(br_classify_solar(-10.0f, BR_CLASS_UNKNOWN) == BR_CLASS_DARK);
    CHECK(br_classify_solar(5.0f, BR_CLASS_UNKNOWN) == BR_CLASS_BRIGHT);
    CHECK(br_classify_solar(-3.0f, BR_CLASS_DARK) == BR_CLASS_DARK);
    CHECK(br_classify_solar(-3.0f, BR_CLASS_BRIGHT) == BR_CLASS_BRIGHT);
    CHECK(br_classify_solar(-3.0f, BR_CLASS_UNKNOWN) == BR_CLASS_UNKNOWN);
}

static void test_roundtrip(void)
{
    const char *json =
        "{\"enabled\":true,\"min\":6,\"default\":45,\"sensor\":\"sensor.lux\","
        "\"dark_lux\":3.5,\"bright_lux\":80,\"stale_s\":90,\"override_min\":5,"
        "\"rules\":[{\"days\":31,\"from\":0,\"to\":1440,\"level\":77,\"amb\":0,\"prio\":9}]}";
    br_config_t a, b;
    CHECK(br_config_parse(json, &a));
    char buf[3072];
    int n = br_config_to_json(&a, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(n < (int)sizeof(buf));
    CHECK(br_config_parse(buf, &b));
    CHECK(b.enabled == a.enabled);
    CHECK(b.min_pct == a.min_pct);
    CHECK(b.default_level == a.default_level);
    CHECK(strcmp(b.sensor, a.sensor) == 0);
    CHECK(b.bright_lux == a.bright_lux);
    CHECK(b.rule_count == a.rule_count);
    CHECK(b.rules[0].days == a.rules[0].days);
    CHECK(b.rules[0].level == a.rules[0].level);

    /* Tiny buffer refuses instead of truncating. */
    CHECK(br_config_to_json(&a, buf, 10) == 0);
}

int main(void)
{
    test_defaults();
    test_parse();
    test_matching();
    test_overnight_day_mask();
    test_floor();
    test_classify();
    test_roundtrip();

    printf("%d checks, %d failures\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
