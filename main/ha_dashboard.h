#pragma once

/**
 * @file ha_dashboard.h
 * @brief Home Assistant dashboard layout schema, grid rules and domain mapping.
 *
 * This module is deliberately free of ESP-IDF and LVGL dependencies: the web
 * handler validates with it, the poll task parses entity JSON with it, the LVGL
 * page renders from it, and test/host/test_ha_dashboard.c exercises the same
 * code on a development machine.
 *
 * ── Layout schema (stored in the existing "ha_tiles" NVS string key) ──
 *
 *   {
 *     "version": 3,
 *     "cols": 4,
 *     "rows": 4,
 *     "pages": 1,                      // 1..HA_DASH_MAX_PAGES
 *     "default_page": 0,               // sub-page the display opens on
 *     "tiles": [
 *       {
 *         "id": "t1",
 *         "entity_id": "light.living_room",
 *         "label": "Living Room Light",
 *         "icon": "light",              // optional override
 *         "unit": "",                   // optional override
 *         "attribute": "",              // optional: read attributes.<name> instead of state
 *         "page": 0,                    // sub-page (v3; absent = 0)
 *         "x": 0, "y": 0, "w": 2, "h": 1,
 *         "color": "#f59e0b",           // optional accent
 *         "bg": "#1a1d24"               // optional card background
 *       }
 *     ]
 *   }
 *
 * Supported tile sizes are 1x1, 2x1, 1x2 and 2x2, plus a full-width 4x2
 * "hero" card reserved for media_player tiles. Every page is the
 * same fixed 4x4 grid (the panel is 720x720, the renderer maps cells to
 * pixels). Every tile must be inside the canvas and tiles may not overlap
 * within their page; the same cell on two different pages is allowed. Up to
 * three pages are supported and the tile cap (HA_DASH_MAX_TILES) is shared by
 * all pages so NVS and RAM stay bounded.
 *
 * A legacy row layout ({"rows":[[tile,...],...]}) is migrated on read: each
 * tile becomes a 1x1 cell on page 0 in row-major order, preserving entity,
 * label, unit and the old display colour where possible. This keeps devices
 * that upgrade with an existing HA page configured from losing their entities.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HA_DASH_MAX_TILES      12
#define HA_DASH_MAX_PAGES       3
#define HA_DASH_GRID_COLS       4
#define HA_DASH_TYPE_LEN       16
#define HA_DASH_AUX_LEN        48
#define HA_RULE_MAX             3
#define HA_RULE_STATE_LEN      24
#define HA_VIEW_HISTORY_POINTS 16
#define HA_VIEW_MAX_OPTIONS     8
#define HA_VIEW_OPTION_LEN     32
#define HA_CAL_EVENTS_MAX       4
#define HA_CAL_TITLE_LEN       40
#define HA_CAL_WHEN_LEN        20
#define HA_VIEW_MODES_MAX       6
#define HA_VIEW_MODE_LEN       20
#define HA_STATUS_MAX_NOTES     4
#define HA_NOTE_TITLE_LEN      48
#define HA_NOTE_MSG_LEN       128
#define HA_STATUS_MAX_TIMERS    4
#define HA_TIMER_NAME_LEN      40
#define HA_TIMER_STATE_LEN     12
#define HA_TIMER_FINISH_LEN    32

/* Upper bound for a media_player tile's output-device picker. */
#define HA_MEDIA_MAX_SOURCES    6
#define HA_MEDIA_SOURCE_LEN    32

/* Local Spotify-capable players discovered through Home Assistant (Cast,
 * Android TV, Apple TV). The rich media card offers them as extra "play on"
 * targets next to the Spotify Connect devices in source_list. */
#define HA_LOCAL_MEDIA_MAX        4
#define HA_LOCAL_MEDIA_ID_LEN    96
#define HA_LOCAL_MEDIA_NAME_LEN  40
#define HA_LOCAL_MEDIA_PLATFORM_LEN 10
#define HA_DASH_GRID_ROWS       4
#define HA_DASH_SCHEMA_VERSION  3

#define HA_DASH_ID_LEN         16
#define HA_DASH_ENTITY_LEN     96
#define HA_DASH_LABEL_LEN      40
#define HA_DASH_ICON_LEN       24
#define HA_DASH_UNIT_LEN       16
#define HA_DASH_ATTR_LEN       32
#define HA_DASH_COLOR_LEN       8

/** Domains the dashboard renders and controls. */
typedef enum {
    HA_DOMAIN_UNKNOWN = 0,
    HA_DOMAIN_LIGHT,
    HA_DOMAIN_SWITCH,
    HA_DOMAIN_INPUT_BOOLEAN,
    HA_DOMAIN_BUTTON,
    HA_DOMAIN_CLIMATE,
    HA_DOMAIN_FAN,
    HA_DOMAIN_HUMIDIFIER,
    HA_DOMAIN_WATER_HEATER,
    HA_DOMAIN_COVER,
    HA_DOMAIN_ALARM,
    HA_DOMAIN_MEDIA_PLAYER,
    HA_DOMAIN_VACUUM,
    HA_DOMAIN_LAWN_MOWER,
    HA_DOMAIN_SENSOR,
    HA_DOMAIN_BINARY_SENSOR,
    HA_DOMAIN_WEATHER,
    HA_DOMAIN_CAMERA,
    HA_DOMAIN_IMAGE,
    HA_DOMAIN_NUMBER,
    HA_DOMAIN_SELECT,
    HA_DOMAIN_DATETIME,
    HA_DOMAIN_LOCK,
    HA_DOMAIN_CALENDAR,
    HA_DOMAIN_ENERGY,
    HA_DOMAIN_POWER_FLOW,
    HA_DOMAIN_FOLDER,
} ha_domain_t;

/** Capability bits — one mapping table drives both the web editor and the
 *  on-device widget builder, so a control can never appear for a domain that
 *  has no service behind it. */
typedef enum {
    HA_CAP_READ_ONLY        = 1u << 0,
    HA_CAP_TOGGLE           = 1u << 1,
    HA_CAP_BRIGHTNESS       = 1u << 2,
    HA_CAP_SPEED            = 1u << 3,
    HA_CAP_HUMIDITY         = 1u << 4,
    HA_CAP_TEMPERATURE      = 1u << 5,
    HA_CAP_HVAC_MODE        = 1u << 6,
    HA_CAP_POSITION         = 1u << 7,
    HA_CAP_OPEN_CLOSE_STOP  = 1u << 8,
    HA_CAP_ALARM_ARM        = 1u << 9,
    HA_CAP_MEDIA_TRANSPORT  = 1u << 10,
    HA_CAP_VACUUM_ACTIONS   = 1u << 11,
    HA_CAP_MOWER_ACTIONS    = 1u << 12,
    HA_CAP_PRESS            = 1u << 13,
    HA_CAP_CAMERA           = 1u << 14,
    HA_CAP_NUMBER           = 1u << 15,
    HA_CAP_SELECT           = 1u << 16,
    HA_CAP_DATETIME         = 1u << 17,
    HA_CAP_LOCK             = 1u << 18,
    HA_CAP_HISTORY          = 1u << 19,
    HA_CAP_CALENDAR         = 1u << 20,
} ha_capability_t;

/** Static per-domain description (capabilities + the service names used). */
typedef struct {
    ha_domain_t domain;
    const char *name;              /* "light", "climate", ... */
    uint32_t    caps;
    const char *icon;              /* default icon key */
    const char *primary_service;   /* tap action, "" = none */
    const char *on_service;        /* "" = none */
    const char *off_service;       /* "" = none */
} ha_domain_info_t;

/** Optional per-tile state/value rule (color or icon override). */
typedef struct {
    char     state[HA_RULE_STATE_LEN]; /* raw state match (or on/off); empty = any */
    bool     has_above;
    float    above;
    bool     has_below;
    float    below;
    bool     has_color;
    uint32_t color;
    char     icon[HA_DASH_ICON_LEN];
} ha_tile_rule_t;

/** One tile in the saved layout. */
typedef struct {
    char        id[HA_DASH_ID_LEN];
    char        entity_id[HA_DASH_ENTITY_LEN];
    char        label[HA_DASH_LABEL_LEN];
    char        icon[HA_DASH_ICON_LEN];
    char        unit[HA_DASH_UNIT_LEN];
    char        attribute[HA_DASH_ATTR_LEN];
    char        type[HA_DASH_TYPE_LEN]; /* optional override: energy/power_flow/folder */
    char        aux[3][HA_DASH_AUX_LEN]; /* extra entities (power flow / folder target) */
    uint8_t     x, y, w, h;
    uint8_t     page;              /* 0..HA_DASH_MAX_PAGES-1 */
    uint8_t     display_mode;      /* sensor/energy view: 0 auto,1 value,2 bar,3 gauge,4 graph */
    uint8_t     popup_mode;        /* 0 default,1 long press,2 tap,3 never */
    uint8_t     decimals;          /* number display precision */
    bool        has_decimals;
    uint8_t     rule_count;
    ha_tile_rule_t rules[HA_RULE_MAX];
    ha_domain_t domain;
    bool        has_accent;
    uint32_t    accent;            /* 0xRRGGBB */
    bool        has_bg;
    uint32_t    bg;                /* 0xRRGGBB, optional card background */
} ha_tile_cfg_t;

/** Parsed layout. */
typedef struct {
    uint8_t       version;
    uint8_t       cols;
    uint8_t       rows;
    uint8_t       page_count;      /* 1..HA_DASH_MAX_PAGES */
    uint8_t       default_page;    /* 0..page_count-1 shown on page entry */
    int           count;
    ha_tile_cfg_t tiles[HA_DASH_MAX_TILES];
} ha_dashboard_t;

/** One entity's presentation-ready state, parsed off the LVGL task. */
typedef struct {
    bool     available;            /* false for unavailable/unknown/missing */
    bool     on;
    char     state[32];            /* raw HA state, lower-case */
    char     value[64];            /* primary display value */
    char     unit[24];             /* effective unit (tile override wins) */
    char     secondary[96];        /* mode / title / position / condition */
    char     icon[HA_DASH_ICON_LEN]; /* effective icon key */
    float    number;               /* current temp / position / percentage */
    float    target;               /* target temp / target humidity */
    int      percent;              /* 0..100 when a percentage is meaningful */
    bool     supports_brightness;
    bool     supports_speed;
    bool     supports_humidity;
    bool     supports_temperature;
    bool     supports_mode;
    bool     supports_position;

    /* media_player rich metadata. `secondary` carries the track title (the
     * legacy media tile label); these add the artist, the signed artwork URL
     * and the playback position used by the rich media card. */
    char     media_artist[96];
    char     media_source[48];
    char     media_picture[192];
    int      media_position_s;
    int      media_duration_s;
    /* Output device list from the entity's `source_list`; the rich card uses
     * it for its "Play on" picker. */
    uint8_t  media_source_count;
    char     media_sources[HA_MEDIA_MAX_SOURCES][HA_MEDIA_SOURCE_LEN];

    /* Number / select / datetime / lock / weather / light extras. */
    bool     has_range;
    float    min_val;
    float    max_val;
    float    step;
    uint8_t  option_count;
    char     options[HA_VIEW_MAX_OPTIONS][HA_VIEW_OPTION_LEN];
    bool     has_date;
    bool     has_time;
    int      year, month, day;
    int      hour, minute, second;
    bool     supports_color_temp;
    float    color_temp;
    float    min_color_temp;
    float    max_color_temp;
    float    humidity;
    float    wind_speed;
    float    pressure;
    bool     has_humidity;
    bool     has_wind;
    bool     has_pressure;
    uint8_t  mode_count;
    char     modes[HA_VIEW_MODES_MAX][HA_VIEW_MODE_LEN];
    bool     supports_tilt;
    float    tilt;
    bool     supports_volume;
    float    volume;

    /* Additional entities (Power Flow: primary = solar/home, aux = grid/battery/etc). */
    float    aux_values[3];
    bool     aux_valid[3];

    /* History / calendar cache (filled by the HA poll task). */
    float    history[HA_VIEW_HISTORY_POINTS];
    uint8_t  history_count;
    bool     history_binary;
    bool     history_valid;
    uint8_t  calendar_count;
    char     calendar_titles[HA_CAL_EVENTS_MAX][HA_CAL_TITLE_LEN];
    char     calendar_when[HA_CAL_EVENTS_MAX][HA_CAL_WHEN_LEN];
} ha_entity_view_t;

/** One persistent notification from Home Assistant (Status card). */
typedef struct {
    char title[HA_NOTE_TITLE_LEN];
    char message[HA_NOTE_MSG_LEN];
} ha_note_t;

/** One running timer from Home Assistant (Status card / head-bar pill). */
typedef struct {
    char entity_id[HA_DASH_ENTITY_LEN];
    char name[HA_TIMER_NAME_LEN];
    char state[HA_TIMER_STATE_LEN];        /* active | paused */
    char finishes_at[HA_TIMER_FINISH_LEN]; /* ISO timestamp, may be empty */
} ha_timer_t;

/** Home-wide status snapshot (notifications + running timers). */
typedef struct {
    uint8_t    note_count;
    ha_note_t  notes[HA_STATUS_MAX_NOTES];
    uint8_t    timer_count;
    ha_timer_t timers[HA_STATUS_MAX_TIMERS];
} ha_status_t;

/** One local Spotify-capable player from homeassistant's media_player list. */
typedef struct {
    char entity_id[HA_LOCAL_MEDIA_ID_LEN];
    char name[HA_LOCAL_MEDIA_NAME_LEN];
    char platform[HA_LOCAL_MEDIA_PLATFORM_LEN];  /* cast | androidtv | appletv */
} ha_local_media_t;

/**
 * Parse the JSON array returned by the on-demand HA template that lists local
 * Cast / Android TV / Apple TV media players.
 *
 * Expected shape (produced by ha_client's template): [[entity_id, name,
 * platform], ...]. Unknown/short rows are skipped. Returns the number of
 * entries written (bounded by @p max_count).
 */
int ha_local_media_parse(const char *json, ha_local_media_t *out, int max_count);

/** Parse and validate @p json (new schema or legacy rows). On error returns an
 *  ESP-style error and writes a short human-readable reason into @p err.
 *  ESP_ERR_INVALID_ARG = NULL, ESP_ERR_INVALID_SIZE = too many tiles,
 *  ESP_ERR_INVALID_STATE = schema/grid/entity error. */
int ha_dashboard_parse(const char *json, ha_dashboard_t *out,
                       char *err, size_t err_len);

/** Validate/normalize an already-populated layout. Derives missing ids,
 *  labels and domains, then checks grid bounds, tile sizes and collisions.
 *  Returns 0 on success, non-zero on error (with @p err filled). */
int ha_dashboard_validate(ha_dashboard_t *layout, char *err, size_t err_len);

/** Serialize to a compact JSON string. Returns false when @p out is too small
 *  or @p layout is invalid. The output is what gets persisted in NVS. */
bool ha_dashboard_serialize(const ha_dashboard_t *layout,
                            char *out, size_t out_len);

/** Find the first free rectangle of @p w x @p h cells on @p page. Returns true
 *  and writes the origin on success. @p skip_index ignores one tile (for moving
 *  it). */
bool ha_dashboard_find_free(const ha_dashboard_t *layout, int page, int skip_index,
                            int w, int h, int *x_out, int *y_out);

/** True when @p w x @p h at (@p x,@p y) fits on @p page and does not overlap
 *  any tile of that page except @p skip_index. */
bool ha_dashboard_can_place(const ha_dashboard_t *layout, int page, int skip_index,
                            int x, int y, int w, int h);

/** The domain table entry for @p domain (never NULL; unknown returns a generic
 *  read-only row). */
const ha_domain_info_t *ha_domain_info(ha_domain_t domain);

/** Derive the domain from an entity_id's prefix. */
ha_domain_t ha_domain_from_entity(const char *entity_id);

/** Parse the prefix of an entity id into a domain name. */
const char *ha_domain_name(ha_domain_t domain);

/** True if @p w x @p h is one of the four generic tile sizes. */
bool ha_tile_size_supported(int w, int h);

/** True if @p w x @p h is allowed for @p domain. The 4x2 full-width card is
 *  reserved for media_player tiles; everything else is limited to the generic
 *  sizes. */
bool ha_tile_size_supported_for(ha_domain_t domain, int w, int h);

/** Build a presentation-ready view from a parsed HA entity JSON object.
 *  @p cfg supplies the tile's unit/icon overrides and optional attribute.
 *  This function never touches the network or LVGL; callers may use it from a
 *  poll task and from host tests. */
void ha_domain_apply_entity(const ha_tile_cfg_t *cfg, const cJSON *entity,
                            ha_entity_view_t *view);

/** Humanize an HA state token: "not_home" -> "Not home". */
void ha_humanize_state(const char *raw, char *out, size_t out_len);

/** Default label derived from an entity id ("sensor.outside_temp" ->
 *  "Outside Temp"). */
void ha_label_from_entity(const char *entity_id, char *out, size_t out_len);

/** Resolve the tile's default icon key from its domain. */
const char *ha_icon_for_domain(ha_domain_t domain);

/** Apply a tile's optional state/value rules to @p view. The first rule whose
 *  conditions all match wins and may override the accent colour and/or icon
 *  key. Returns true when a rule matched. Pure (host-tested). */
bool ha_tile_rules_apply(const ha_tile_cfg_t *cfg, const ha_entity_view_t *view,
                         bool *has_color, uint32_t *color,
                         char *icon, size_t icon_len);

/** Parse one HA /api/history/period response (series array of state objects)
 *  into a downsampled numeric series. Binary sensors are normalized to 0/1.
 *  Returns the number of points written (0..max_points). */
int ha_history_parse(const char *json, bool binary, float *out, int max_points);

/** Parse one HA /api/calendars/<entity> response (array of events) into
 *  @p view's calendar_* fields and update value/secondary for the tile. */
int ha_calendar_parse(const char *json, ha_entity_view_t *view);

/** Parse the small JSON status template response (notifications + timers)
 *  into @p out. Returns the total number of entries written. */
int ha_status_parse(const char *json, ha_status_t *out);

/** Parse a numeric HA state string (full-string match, finite). */
bool ha_state_to_number(const char *raw, float *out);

#ifdef __cplusplus
}
#endif
