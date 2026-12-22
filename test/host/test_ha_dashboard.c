/**
 * @file test_ha_dashboard.c
 * @brief Host tests for main/ha_dashboard.c — the pure layout schema, grid
 *        rules, domain mapping and entity->view projection used by the HA
 *        dashboard (web builder + on-device renderer).
 *
 * Compiles the real firmware source against the vendored cJSON; no ESP-IDF,
 * FreeRTOS or LVGL.
 */

#include "ha_dashboard.h"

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

#define CHECK_STR(a, b) do { \
    g_checks++; \
    if (strcmp((a), (b)) != 0) { \
        g_fail++; \
        fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, (a), (b)); \
    } \
} while (0)

static cJSON *entity_from_json(const char *json)
{
    cJSON *root = cJSON_Parse(json);
    return root;
}

static void test_domains(void)
{
    CHECK(ha_domain_from_entity("light.kitchen") == HA_DOMAIN_LIGHT);
    CHECK(ha_domain_from_entity("switch.pump") == HA_DOMAIN_SWITCH);
    CHECK(ha_domain_from_entity("input_boolean.guest") == HA_DOMAIN_INPUT_BOOLEAN);
    CHECK(ha_domain_from_entity("button.restart") == HA_DOMAIN_BUTTON);
    CHECK(ha_domain_from_entity("climate.hall") == HA_DOMAIN_CLIMATE);
    CHECK(ha_domain_from_entity("fan.ceiling") == HA_DOMAIN_FAN);
    CHECK(ha_domain_from_entity("humidifier.bedroom") == HA_DOMAIN_HUMIDIFIER);
    CHECK(ha_domain_from_entity("water_heater.tank") == HA_DOMAIN_WATER_HEATER);
    CHECK(ha_domain_from_entity("cover.garage") == HA_DOMAIN_COVER);
    CHECK(ha_domain_from_entity("alarm_control_panel.house") == HA_DOMAIN_ALARM);
    CHECK(ha_domain_from_entity("media_player.tv") == HA_DOMAIN_MEDIA_PLAYER);
    CHECK(ha_domain_from_entity("vacuum.roomba") == HA_DOMAIN_VACUUM);
    CHECK(ha_domain_from_entity("lawn_mower.mower") == HA_DOMAIN_LAWN_MOWER);
    CHECK(ha_domain_from_entity("sensor.temp") == HA_DOMAIN_SENSOR);
    CHECK(ha_domain_from_entity("binary_sensor.door") == HA_DOMAIN_BINARY_SENSOR);
    CHECK(ha_domain_from_entity("weather.home") == HA_DOMAIN_WEATHER);
    CHECK(ha_domain_from_entity("camera.drive") == HA_DOMAIN_CAMERA);
    CHECK(ha_domain_from_entity("image.snapshot") == HA_DOMAIN_IMAGE);
    CHECK(ha_domain_from_entity("nonsense") == HA_DOMAIN_UNKNOWN);
    CHECK(ha_domain_from_entity(NULL) == HA_DOMAIN_UNKNOWN);

    CHECK_STR(ha_domain_name(HA_DOMAIN_LIGHT), "light");
    CHECK_STR(ha_domain_name(HA_DOMAIN_CAMERA), "camera");
    CHECK_STR(ha_icon_for_domain(HA_DOMAIN_CLIMATE), "thermostat");

    /* Capability table sanity: every control the renderer might draw has a
     * matching service in the domain table. */
    const ha_domain_info_t *light = ha_domain_info(HA_DOMAIN_LIGHT);
    CHECK((light->caps & HA_CAP_TOGGLE) != 0);
    CHECK((light->caps & HA_CAP_BRIGHTNESS) != 0);
    CHECK_STR(light->on_service, "turn_on");
    const ha_domain_info_t *button = ha_domain_info(HA_DOMAIN_BUTTON);
    CHECK_STR(button->primary_service, "press");
    CHECK((button->caps & HA_CAP_PRESS) != 0);
}

static void test_humanize_and_label(void)
{
    char buf[64];
    ha_humanize_state("not_home", buf, sizeof(buf));
    CHECK_STR(buf, "Not home");
    ha_humanize_state("heat_cool", buf, sizeof(buf));
    CHECK_STR(buf, "Heat cool");
    ha_humanize_state("", buf, sizeof(buf));
    CHECK_STR(buf, "Unknown");

    ha_label_from_entity("sensor.outside_temp", buf, sizeof(buf));
    CHECK_STR(buf, "Outside Temp");
    ha_label_from_entity("light.living_room", buf, sizeof(buf));
    CHECK_STR(buf, "Living Room");
    ha_label_from_entity("", buf, sizeof(buf));
    CHECK_STR(buf, "Tile");
}

static void test_tile_sizes(void)
{
    CHECK(ha_tile_size_supported(1, 1));
    CHECK(ha_tile_size_supported(2, 1));
    CHECK(ha_tile_size_supported(1, 2));
    CHECK(ha_tile_size_supported(2, 2));
    CHECK(!ha_tile_size_supported(3, 1));
    CHECK(!ha_tile_size_supported(1, 3));
    CHECK(!ha_tile_size_supported(0, 1));

    /* The 4x2 hero card is media_player-only. */
    CHECK(!ha_tile_size_supported(4, 2));
    CHECK(ha_tile_size_supported_for(HA_DOMAIN_MEDIA_PLAYER, 4, 2));
    CHECK(!ha_tile_size_supported_for(HA_DOMAIN_LIGHT, 4, 2));
    CHECK(!ha_tile_size_supported_for(HA_DOMAIN_MEDIA_PLAYER, 3, 2));
    CHECK(ha_tile_size_supported_for(HA_DOMAIN_LIGHT, 2, 2));
    CHECK(ha_tile_size_supported_for(HA_DOMAIN_MEDIA_PLAYER, 2, 2));
}

static void test_parse_and_validate(void)
{
    ha_dashboard_t d;
    char err[128];

    /* Empty layout is valid. */
    CHECK(ha_dashboard_parse("", &d, err, sizeof(err)) == 0);
    CHECK(d.count == 0);

    /* New schema, two non-overlapping tiles. */
    const char *ok =
        "{\"version\":2,\"cols\":4,\"rows\":4,\"tiles\":["
        "{\"id\":\"a\",\"entity_id\":\"light.kitchen\",\"label\":\"Kitchen\","
        "\"x\":0,\"y\":0,\"w\":2,\"h\":1,\"color\":\"#f59e0b\",\"bg\":\"#112233\"},"
        "{\"id\":\"b\",\"entity_id\":\"sensor.temp\",\"unit\":\"C\","
        "\"x\":2,\"y\":0,\"w\":2,\"h\":1}"
        "]}";
    CHECK(ha_dashboard_parse(ok, &d, err, sizeof(err)) == 0);
    CHECK(d.count == 2);
    CHECK(d.tiles[0].domain == HA_DOMAIN_LIGHT);
    CHECK(d.tiles[0].w == 2 && d.tiles[0].h == 1);
    CHECK(d.tiles[0].has_accent);
    CHECK(d.tiles[0].accent == 0xf59e0b);
    CHECK(d.tiles[0].has_bg);
    CHECK(d.tiles[0].bg == 0x112233);
    CHECK(d.tiles[1].domain == HA_DOMAIN_SENSOR);
    CHECK_STR(d.tiles[1].unit, "C");

    /* Overlap is rejected. */
    const char *overlap =
        "{\"tiles\":["
        "{\"entity_id\":\"light.a\",\"x\":0,\"y\":0,\"w\":2,\"h\":2},"
        "{\"entity_id\":\"light.b\",\"x\":1,\"y\":1,\"w\":2,\"h\":2}"
        "]}";
    CHECK(ha_dashboard_parse(overlap, &d, err, sizeof(err)) != 0);
    CHECK(strstr(err, "overlap") != NULL);

    /* Out of bounds is rejected. */
    const char *oob =
        "{\"tiles\":[{\"entity_id\":\"light.a\",\"x\":3,\"y\":3,\"w\":2,\"h\":2}]}";
    CHECK(ha_dashboard_parse(oob, &d, err, sizeof(err)) != 0);
    CHECK(strstr(err, "grid") != NULL);

    /* Unsupported size is rejected. */
    const char *bad_size =
        "{\"tiles\":[{\"entity_id\":\"light.a\",\"x\":0,\"y\":0,\"w\":3,\"h\":1}]}";
    CHECK(ha_dashboard_parse(bad_size, &d, err, sizeof(err)) != 0);
    CHECK(strstr(err, "size") != NULL);

    /* Too many tiles. */
    char many[4096];
    strcpy(many, "{\"tiles\":[");
    for (int i = 0; i < HA_DASH_MAX_TILES + 1; i++) {
        char t[96];
        snprintf(t, sizeof(t), "%s{\"entity_id\":\"light.a%d\",\"x\":%d,\"y\":0,\"w\":1,\"h\":1}",
                 i ? "," : "", i, i);
        strcat(many, t);
    }
    strcat(many, "]}");
    CHECK(ha_dashboard_parse(many, &d, err, sizeof(err)) != 0);

    /* Invalid entity (no dot) is rejected. */
    const char *bad_entity =
        "{\"tiles\":[{\"entity_id\":\"nodot\",\"x\":0,\"y\":0,\"w\":1,\"h\":1}]}";
    CHECK(ha_dashboard_parse(bad_entity, &d, err, sizeof(err)) != 0);
}

static void test_legacy_migration(void)
{
    ha_dashboard_t d;
    char err[128];
    const char *legacy =
        "{\"defaults\":{},\"rows\":[["
        "{\"entity_id\":\"sensor.a\",\"attr\":\"state\",\"label\":\"A\",\"type\":\"number\",\"unit\":\"%\"},"
        "{\"entity_id\":\"sensor.b\",\"attr\":\"temperature\",\"label\":\"B\"}"
        "],[]]}";
    CHECK(ha_dashboard_parse(legacy, &d, err, sizeof(err)) == 0);
    CHECK(d.count == 2);
    CHECK_STR(d.tiles[0].entity_id, "sensor.a");
    CHECK_STR(d.tiles[0].label, "A");
    CHECK_STR(d.tiles[0].unit, "%");
    CHECK(d.tiles[0].attribute[0] == '\0');   /* "state" -> no override */
    CHECK_STR(d.tiles[1].attribute, "temperature");
    CHECK(d.tiles[0].x == 0 && d.tiles[0].y == 0);
    CHECK(d.tiles[1].x == 1 && d.tiles[1].y == 0);
}

static void test_grid_placement(void)
{
    ha_dashboard_t d;
    char err[128];
    memset(&d, 0, sizeof(d));
    d.version = HA_DASH_SCHEMA_VERSION;
    d.count = 1;
    strcpy(d.tiles[0].entity_id, "light.a");
    d.tiles[0].x = 0; d.tiles[0].y = 0; d.tiles[0].w = 2; d.tiles[0].h = 2;
    CHECK(ha_dashboard_validate(&d, err, sizeof(err)) == 0);

    CHECK(!ha_dashboard_can_place(&d, 0, -1, 0, 0, 1, 1));
    CHECK(!ha_dashboard_can_place(&d, 0, -1, 1, 1, 2, 2));
    CHECK(ha_dashboard_can_place(&d, 0, -1, 2, 0, 2, 2));
    CHECK(ha_dashboard_can_place(&d, 0, -1, 0, 0, 1, 1) == false);
    /* Moving the only tile ignores itself. */
    CHECK(ha_dashboard_can_place(&d, 0, 0, 0, 0, 2, 2));

    int x = -1, y = -1;
    CHECK(ha_dashboard_find_free(&d, 0, -1, 2, 1, &x, &y));
    CHECK(x == 2 && y == 0);
    CHECK(ha_dashboard_find_free(&d, 0, -1, 1, 1, &x, &y));
    CHECK(x == 2 && y == 0);
}

static void test_serialize_roundtrip(void)
{
    ha_dashboard_t d;
    char err[128];
    const char *src =
        "{\"tiles\":["
        "{\"id\":\"t1\",\"entity_id\":\"light.kitchen\",\"label\":\"Kitchen\","
        "\"icon\":\"light\",\"unit\":\"\",\"x\":0,\"y\":0,\"w\":2,\"h\":1,"
        "\"color\":\"#10b981\",\"bg\":\"#112233\"},"
        "{\"entity_id\":\"climate.hall\",\"x\":0,\"y\":1,\"w\":2,\"h\":2}"
        "]}";
    CHECK(ha_dashboard_parse(src, &d, err, sizeof(err)) == 0);

    char out[1024];
    CHECK(ha_dashboard_serialize(&d, out, sizeof(out)));
    CHECK(strstr(out, "\"tiles\"") != NULL);
    CHECK(strstr(out, "\"entity_id\":\"climate.hall\"") != NULL);
    CHECK(strstr(out, "\"bg\":\"#112233\"") != NULL);

    ha_dashboard_t d2;
    CHECK(ha_dashboard_parse(out, &d2, err, sizeof(err)) == 0);
    CHECK(d2.count == d.count);
    CHECK_STR(d2.tiles[0].entity_id, d.tiles[0].entity_id);
    CHECK_STR(d2.tiles[1].entity_id, d.tiles[1].entity_id);
    CHECK(d2.tiles[1].w == 2 && d2.tiles[1].h == 2);

    /* A too-small buffer fails cleanly. */
    char tiny[8];
    CHECK(!ha_dashboard_serialize(&d, tiny, sizeof(tiny)));
}

static void test_apply_media_sources(void)
{
    cJSON *e = entity_from_json(
        "{\"state\":\"playing\",\"attributes\":{"
        "\"media_title\":\"Song\",\"media_artist\":\"Artist\","
        "\"source\":\"Home Theatre\","
        "\"source_list\":[\"Home Theatre\",\"iPhone\",\"Kitchen\"],"
        "\"media_duration\":221,\"media_position\":42,"
        "\"friendly_name\":\"Spotify\"}}");
    ha_tile_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "media_player.spotify_wai_si_qi");
    cfg.domain = HA_DOMAIN_MEDIA_PLAYER;

    ha_entity_view_t v;
    memset(&v, 0, sizeof(v));
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.available);
    CHECK(v.on);
    CHECK_STR(v.secondary, "Song");
    CHECK_STR(v.media_artist, "Artist");
    CHECK_STR(v.media_source, "Home Theatre");
    CHECK(v.media_source_count == 3);
    CHECK_STR(v.media_sources[0], "Home Theatre");
    CHECK_STR(v.media_sources[1], "iPhone");
    CHECK_STR(v.media_sources[2], "Kitchen");
    CHECK(v.media_duration_s == 221);
    CHECK(v.media_position_s == 42);
    cJSON_Delete(e);
}

static void test_local_media_parse(void)
{
    const char *json =
        "[[\"media_player.ke_ting\",\"\\u5ba2\\u5ef3\",\"androidtv\"],"
        " [\"media_player.living_room_living_room\",\"Living Room\",\"appletv\"],"
        " [\"bad.row\"],"
        " [\"\",\"No id\",\"cast\"],"
        " [\"media_player.tv\",\"\",\"cast\"],"
        " [\"media_player.cast\",\"TV\",\"cast\"]]";

    ha_local_media_t out[HA_LOCAL_MEDIA_MAX];
    int n = ha_local_media_parse(json, out, HA_LOCAL_MEDIA_MAX);
    CHECK(n == 3);
    CHECK_STR(out[0].entity_id, "media_player.ke_ting");
    CHECK_STR(out[0].name, "客廳");
    CHECK_STR(out[0].platform, "androidtv");
    CHECK_STR(out[1].name, "Living Room");
    CHECK_STR(out[1].platform, "appletv");
    CHECK_STR(out[2].entity_id, "media_player.cast");

    /* Overflow is bounded by max_count, and malformed input yields zero. */
    n = ha_local_media_parse(json, out, 1);
    CHECK(n == 1);
    CHECK(ha_local_media_parse("not json", out, HA_LOCAL_MEDIA_MAX) == 0);
    CHECK(ha_local_media_parse("{\"a\":1}", out, HA_LOCAL_MEDIA_MAX) == 0);
    CHECK(ha_local_media_parse("[]", out, HA_LOCAL_MEDIA_MAX) == 0);
    CHECK(ha_local_media_parse(NULL, out, HA_LOCAL_MEDIA_MAX) == 0);
}

static void test_apply_light(void)
{
    cJSON *e = entity_from_json(
        "{\"state\":\"on\",\"attributes\":{\"brightness\":127.5,"
        "\"friendly_name\":\"Kitchen\"}}");
    ha_tile_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "light.kitchen");
    cfg.domain = HA_DOMAIN_LIGHT;

    ha_entity_view_t v;
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.available);
    CHECK(v.on);
    CHECK_STR(v.value, "On");
    CHECK(v.supports_brightness);
    CHECK(v.percent >= 49 && v.percent <= 51);
    CHECK_STR(v.icon, "light");
    cJSON_Delete(e);

    /* Unavailable. */
    e = entity_from_json("{\"state\":\"unavailable\",\"attributes\":{}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(!v.available);
    CHECK_STR(v.value, "--");
    cJSON_Delete(e);

    /* Unit override. */
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "sensor.temp");
    cfg.domain = HA_DOMAIN_SENSOR;
    strcpy(cfg.unit, "F");
    e = entity_from_json("{\"state\":\"72.5\",\"attributes\":{\"unit_of_measurement\":\"C\"}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK_STR(v.value, "72.5");
    CHECK_STR(v.unit, "F");
    CHECK(v.number > 72.4f && v.number < 72.6f);
    cJSON_Delete(e);
}

static void test_apply_climate_cover_camera(void)
{
    ha_tile_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "climate.hall");
    cfg.domain = HA_DOMAIN_CLIMATE;
    cJSON *e = entity_from_json(
        "{\"state\":\"heat\",\"attributes\":{\"current_temperature\":21.5,"
        "\"temperature\":23.0,\"temperature_unit\":\"C\"}}");
    ha_entity_view_t v;
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.available);
    CHECK_STR(v.value, "21.5");
    CHECK(v.supports_temperature);
    CHECK(v.target > 22.9f && v.target < 23.1f);
    CHECK(strstr(v.secondary, "Heat") != NULL);
    cJSON_Delete(e);

    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "cover.garage");
    cfg.domain = HA_DOMAIN_COVER;
    e = entity_from_json("{\"state\":\"open\",\"attributes\":{\"current_position\":40}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.available);
    CHECK_STR(v.value, "Open");
    CHECK(v.supports_position);
    CHECK(v.percent == 40);
    cJSON_Delete(e);

    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "camera.drive");
    cfg.domain = HA_DOMAIN_CAMERA;
    e = entity_from_json("{\"state\":\"recording\",\"attributes\":{}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.available);
    CHECK_STR(v.value, "Snapshot");
    CHECK_STR(v.icon, "camera");
    cJSON_Delete(e);

    /* A button whose state is "unknown" is still pressable. */
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "button.restart");
    cfg.domain = HA_DOMAIN_BUTTON;
    e = entity_from_json("{\"state\":\"unknown\",\"attributes\":{}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.available);
    CHECK_STR(v.value, "Press");
    cJSON_Delete(e);

    /* Alarm armed modes count as on; disarmed does not. */
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "alarm_control_panel.house");
    cfg.domain = HA_DOMAIN_ALARM;
    e = entity_from_json("{\"state\":\"armed_away\",\"attributes\":{\"changed_by\":\"Keypad\"}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.available);
    CHECK(v.on);
    CHECK_STR(v.value, "Armed away");
    CHECK_STR(v.secondary, "Keypad");
    cJSON_Delete(e);
    e = entity_from_json("{\"state\":\"disarmed\",\"attributes\":{}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.available);
    CHECK(!v.on);
    cJSON_Delete(e);

    /* Missing entity. */
    ha_domain_apply_entity(&cfg, NULL, &v);
    CHECK(!v.available);
    CHECK_STR(v.value, "--");
}

static void test_apply_attribute_override(void)
{
    ha_tile_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "sensor.air");
    cfg.domain = HA_DOMAIN_SENSOR;
    strcpy(cfg.attribute, "pm25");
    cJSON *e = entity_from_json(
        "{\"state\":\"42\",\"attributes\":{\"pm25\":\"7.5\",\"pm25_unit\":\"ug/m3\"}}");
    ha_entity_view_t v;
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK_STR(v.value, "7.5");
    CHECK_STR(v.unit, "ug/m3");
    cJSON_Delete(e);
}

static void test_pages(void)
{
    ha_dashboard_t d;
    char err[128];
    const char *v3 =
        "{\"version\":3,\"cols\":4,\"rows\":4,\"pages\":2,\"default_page\":1,"
        "\"tiles\":["
        "{\"id\":\"a\",\"entity_id\":\"light.kitchen\",\"x\":0,\"y\":0,\"w\":2,\"h\":2,\"page\":0},"
        "{\"id\":\"b\",\"entity_id\":\"sensor.temp\",\"x\":0,\"y\":0,\"w\":2,\"h\":2,\"page\":1}"
        "]}";
    CHECK(ha_dashboard_parse(v3, &d, err, sizeof(err)) == 0);
    CHECK(d.page_count == 2);
    CHECK(d.default_page == 1);
    CHECK(d.tiles[0].page == 0);
    CHECK(d.tiles[1].page == 1);

    /* Same cell on different pages is legal; the same page is not. */
    const char *cross_ok =
        "{\"pages\":2,\"tiles\":["
        "{\"entity_id\":\"light.a\",\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"page\":0},"
        "{\"entity_id\":\"light.b\",\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"page\":1}"
        "]}";
    CHECK(ha_dashboard_parse(cross_ok, &d, err, sizeof(err)) == 0);
    const char *same_page =
        "{\"pages\":2,\"tiles\":["
        "{\"entity_id\":\"light.a\",\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"page\":1},"
        "{\"entity_id\":\"light.b\",\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"page\":1}"
        "]}";
    CHECK(ha_dashboard_parse(same_page, &d, err, sizeof(err)) != 0);

    /* The page cap is 3. */
    CHECK(ha_dashboard_parse("{\"pages\":9,\"tiles\":[]}", &d, err, sizeof(err)) == 0);
    CHECK(d.page_count == 3);
    CHECK(d.default_page == 0);

    char out[1024];
    CHECK(ha_dashboard_parse(v3, &d, err, sizeof(err)) == 0);
    CHECK(ha_dashboard_serialize(&d, out, sizeof(out)));
    CHECK(strstr(out, "\"pages\":2") != NULL);
    CHECK(strstr(out, "\"default_page\":1") != NULL);
    CHECK(strstr(out, "\"page\":1") != NULL);

    /* Out-of-range page/default are clamped, not rejected. */
    const char *clamp =
        "{\"pages\":2,\"default_page\":5,\"tiles\":["
        "{\"entity_id\":\"light.a\",\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"page\":7}"
        "]}";
    CHECK(ha_dashboard_parse(clamp, &d, err, sizeof(err)) == 0);
    CHECK(d.default_page == 1);   /* clamped to the last page */
    CHECK(d.tiles[0].page == 1);

    /* Placement is page-local: a tile on page 0 does not block page 1. */
    ha_dashboard_t d3;
    memset(&d3, 0, sizeof(d3));
    d3.version = HA_DASH_SCHEMA_VERSION;
    d3.page_count = 2;
    d3.count = 1;
    strcpy(d3.tiles[0].entity_id, "light.a");
    d3.tiles[0].x = 0; d3.tiles[0].y = 0; d3.tiles[0].w = 1; d3.tiles[0].h = 1;
    int fx = -1, fy = -1;
    CHECK(ha_dashboard_find_free(&d3, 0, -1, 1, 1, &fx, &fy));
    CHECK(fx == 1 && fy == 0);
    CHECK(ha_dashboard_find_free(&d3, 1, -1, 1, 1, &fx, &fy));
    CHECK(fx == 0 && fy == 0);
    CHECK(ha_dashboard_can_place(&d3, 1, -1, 0, 0, 1, 1));
    CHECK(!ha_dashboard_can_place(&d3, 0, -1, 0, 0, 1, 1));
}

static void test_new_domains_and_schema(void)
{
    CHECK(ha_domain_from_entity("number.level") == HA_DOMAIN_NUMBER);
    CHECK(ha_domain_from_entity("input_number.level") == HA_DOMAIN_NUMBER);
    CHECK(ha_domain_from_entity("select.mode") == HA_DOMAIN_SELECT);
    CHECK(ha_domain_from_entity("input_select.mode") == HA_DOMAIN_SELECT);
    CHECK(ha_domain_from_entity("datetime.alarm") == HA_DOMAIN_DATETIME);
    CHECK(ha_domain_from_entity("input_datetime.alarm") == HA_DOMAIN_DATETIME);
    CHECK(ha_domain_from_entity("time.alarm") == HA_DOMAIN_DATETIME);
    CHECK(ha_domain_from_entity("date.alarm") == HA_DOMAIN_DATETIME);
    CHECK(ha_domain_from_entity("lock.front") == HA_DOMAIN_LOCK);
    CHECK(ha_domain_from_entity("calendar.family") == HA_DOMAIN_CALENDAR);
    CHECK_STR(ha_icon_for_domain(HA_DOMAIN_LOCK), "lock");
    CHECK_STR(ha_icon_for_domain(HA_DOMAIN_POWER_FLOW), "flow");

    ha_dashboard_t d;
    char err[128];
    const char *cfgjson =
        "{\"pages\":2,\"tiles\":["
        "{\"entity_id\":\"sensor.power\",\"type\":\"energy\",\"x\":0,\"y\":0,\"w\":2,\"h\":1,"
        " \"display\":\"graph\",\"popup\":\"tap\",\"decimals\":2,"
        " \"rules\":[{\"above\":100,\"color\":\"#ff0000\",\"icon\":\"bolt\"},"
        "             {\"state\":\"on\",\"color\":\"#00ff00\"}]},"
        "{\"entity_id\":\"sensor.solar\",\"type\":\"power_flow\",\"x\":2,\"y\":0,\"w\":2,\"h\":2,"
        " \"aux\":[\"sensor.grid\",\"sensor.battery\",\"sensor.home\"]},"
        "{\"label\":\"Scenes\",\"type\":\"folder\",\"aux\":[\"script.a\",\"script.b\"],"
        " \"x\":0,\"y\":1,\"w\":2,\"h\":1}"
        "]}";
    CHECK(ha_dashboard_parse(cfgjson, &d, err, sizeof(err)) == 0);
    CHECK(d.tiles[0].domain == HA_DOMAIN_ENERGY);
    CHECK(d.tiles[0].display_mode == 4);
    CHECK(d.tiles[0].popup_mode == 2);
    CHECK(d.tiles[0].has_decimals && d.tiles[0].decimals == 2);
    CHECK(d.tiles[0].rule_count == 2);
    CHECK(d.tiles[0].rules[0].has_above && d.tiles[0].rules[0].has_color);
    CHECK_STR(d.tiles[0].rules[0].icon, "bolt");
    CHECK(d.tiles[1].domain == HA_DOMAIN_POWER_FLOW);
    CHECK_STR(d.tiles[1].aux[0], "sensor.grid");
    CHECK(d.tiles[2].domain == HA_DOMAIN_FOLDER);
    CHECK_STR(d.tiles[2].label, "Scenes");
    CHECK_STR(d.tiles[2].aux[1], "script.b");

    char out[2048];
    CHECK(ha_dashboard_serialize(&d, out, sizeof(out)));
    CHECK(strstr(out, "\"type\":\"energy\"") != NULL);
    CHECK(strstr(out, "\"type\":\"power_flow\"") != NULL);
    CHECK(strstr(out, "\"display\":\"graph\"") != NULL);
    CHECK(strstr(out, "\"popup\":\"tap\"") != NULL);
    CHECK(strstr(out, "\"rules\"") != NULL);
    CHECK(strstr(out, "sensor.battery") != NULL);
}

static void test_new_domain_views(void)
{
    ha_tile_cfg_t cfg;
    ha_entity_view_t v;

    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "number.level");
    cfg.domain = HA_DOMAIN_NUMBER;
    cJSON *e = entity_from_json(
        "{\"state\":\"42.5\",\"attributes\":{\"min\":0,\"max\":100,\"step\":0.5}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.available && v.has_range);
    CHECK(v.min_val == 0.0f && v.max_val == 100.0f && v.step == 0.5f);
    CHECK(v.number > 42.4f && v.number < 42.6f);
    CHECK_STR(v.value, "42.5");
    cJSON_Delete(e);

    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "input_select.mode");
    cfg.domain = HA_DOMAIN_SELECT;
    e = entity_from_json(
        "{\"state\":\"movie\",\"attributes\":{\"options\":[\"movie\",\"music\",\"off\"]}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK_STR(v.value, "Movie");
    CHECK(v.option_count == 3);
    CHECK_STR(v.options[1], "music");
    cJSON_Delete(e);

    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "input_datetime.alarm");
    cfg.domain = HA_DOMAIN_DATETIME;
    e = entity_from_json(
        "{\"state\":\"2026-12-22 07:30:00\",\"attributes\":{\"has_date\":true,\"has_time\":true}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.has_date && v.has_time);
    CHECK(v.year == 2026 && v.month == 12 && v.day == 22);
    CHECK(v.hour == 7 && v.minute == 30);
    CHECK_STR(v.value, "2026-12-22 07:30");
    cJSON_Delete(e);

    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "time.bedtime");
    cfg.domain = HA_DOMAIN_DATETIME;
    e = entity_from_json("{\"state\":\"22:15:00\",\"attributes\":{}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.has_time && !v.has_date);
    CHECK_STR(v.value, "22:15");
    cJSON_Delete(e);

    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "lock.front_door");
    cfg.domain = HA_DOMAIN_LOCK;
    e = entity_from_json("{\"state\":\"locked\",\"attributes\":{\"changed_by\":\"Keypad\"}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.available && v.on);
    CHECK_STR(v.value, "Locked");
    cJSON_Delete(e);

    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "weather.home");
    cfg.domain = HA_DOMAIN_WEATHER;
    e = entity_from_json(
        "{\"state\":\"sunny\",\"attributes\":{\"temperature\":21.5,\"temperature_unit\":\"\xc2\xb0" "C\","
        "\"humidity\":55,\"wind_speed\":12,\"pressure\":1013}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.has_humidity && v.has_wind && v.has_pressure);
    CHECK(v.humidity > 54.9f && v.wind_speed == 12.0f && v.pressure == 1013.0f);
    cJSON_Delete(e);

    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.entity_id, "light.lamp");
    cfg.domain = HA_DOMAIN_LIGHT;
    e = entity_from_json(
        "{\"state\":\"on\",\"attributes\":{\"brightness\":128,\"color_temp_kelvin\":2700,"
        "\"min_color_temp_kelvin\":2000,\"max_color_temp_kelvin\":6500}}");
    ha_domain_apply_entity(&cfg, e, &v);
    CHECK(v.supports_color_temp);
    CHECK(v.color_temp == 2700.0f);
    cJSON_Delete(e);
}

static void test_rules_and_parsers(void)
{
    ha_tile_cfg_t cfg;
    ha_entity_view_t v;
    memset(&cfg, 0, sizeof(cfg));
    cfg.rule_count = 2;
    strcpy(cfg.rules[0].state, "on");
    cfg.rules[0].has_color = true;
    cfg.rules[0].color = 0x112233;
    strcpy(cfg.rules[0].icon, "light");
    cfg.rules[1].has_above = true;
    cfg.rules[1].above = 50;
    cfg.rules[1].has_color = true;
    cfg.rules[1].color = 0x445566;
    memset(&v, 0, sizeof(v));
    v.available = true;
    v.on = true;
    v.number = 10;
    strcpy(v.value, "72");
    strcpy(v.state, "on");
    bool has_color = false;
    uint32_t color = 0;
    char icon[HA_DASH_ICON_LEN] = {0};
    CHECK(ha_tile_rules_apply(&cfg, &v, &has_color, &color, icon, sizeof(icon)));
    CHECK(has_color && color == 0x112233);
    CHECK_STR(icon, "light");
    v.on = false;
    strcpy(v.state, "off");
    strcpy(v.value, "72");
    CHECK(ha_tile_rules_apply(&cfg, &v, &has_color, &color, icon, sizeof(icon)));
    CHECK(has_color && color == 0x445566);
    CHECK_STR(icon, "");
    v.available = false;
    CHECK(!ha_tile_rules_apply(&cfg, &v, &has_color, &color, icon, sizeof(icon)));

    const char *hist =
        "[[{\"state\":\"1\"},{\"state\":\"2\"},{\"state\":\"3\"},"
        "{\"state\":\"4\"},{\"state\":\"unavailable\"},{\"state\":\"5\"}]]";
    float pts[16];
    int n = ha_history_parse(hist, false, pts, 4);
    CHECK(n == 4);
    CHECK(pts[0] == 1.0f && pts[3] == 5.0f);
    n = ha_history_parse(hist, false, pts, 16);
    CHECK(n == 5);
    const char *bhist = "[[{\"state\":\"off\"},{\"state\":\"on\"},{\"state\":\"off\"}]]";
    n = ha_history_parse(bhist, true, pts, 16);
    CHECK(n == 3 && pts[0] == 0.0f && pts[1] == 1.0f);

    const char *cal =
        "[{\"summary\":\"Dentist\",\"start\":{\"dateTime\":\"2026-12-22T18:30:00+00:00\"}},"
        " {\"summary\":\"Holiday\",\"start\":{\"date\":\"2026-12-25\"}}]";
    memset(&v, 0, sizeof(v));
    v.available = true;
    n = ha_calendar_parse(cal, &v);
    CHECK(n == 2);
    CHECK_STR(v.calendar_titles[0], "Dentist");
    CHECK_STR(v.calendar_when[0], "18:30");
    CHECK_STR(v.calendar_titles[1], "Holiday");
    CHECK_STR(v.calendar_when[1], "All day");
    CHECK_STR(v.value, "18:30");
    CHECK_STR(v.secondary, "Dentist");

    const char *status =
        "{\"notes\":[{\"title\":\"Door\",\"message\":\"Front door open\"}],"
        "\"timers\":[{\"name\":\"Egg\",\"state\":\"active\","
        "\"finishes\":\"2026-12-22T18:00:00+00:00\",\"entity_id\":\"timer.egg\"}]}";
    ha_status_t st;
    n = ha_status_parse(status, &st);
    CHECK(n == 2);
    CHECK(st.note_count == 1 && st.timer_count == 1);
    CHECK_STR(st.notes[0].title, "Door");
    CHECK_STR(st.notes[0].message, "Front door open");
    CHECK_STR(st.timers[0].name, "Egg");
    CHECK_STR(st.timers[0].state, "active");
    CHECK_STR(st.timers[0].entity_id, "timer.egg");
}

int main(void)
{
    test_domains();
    test_humanize_and_label();
    test_tile_sizes();
    test_parse_and_validate();
    test_legacy_migration();
    test_grid_placement();
    test_serialize_roundtrip();
    test_pages();
    test_apply_light();
    test_apply_media_sources();
    test_local_media_parse();
    test_apply_climate_cover_camera();
    test_apply_attribute_override();
    test_new_domains_and_schema();
    test_new_domain_views();
    test_rules_and_parsers();

    printf("%d checks, %d failures\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
