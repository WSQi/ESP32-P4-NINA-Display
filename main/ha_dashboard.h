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

/** One tile in the saved layout. */
typedef struct {
    char        id[HA_DASH_ID_LEN];
    char        entity_id[HA_DASH_ENTITY_LEN];
    char        label[HA_DASH_LABEL_LEN];
    char        icon[HA_DASH_ICON_LEN];
    char        unit[HA_DASH_UNIT_LEN];
    char        attribute[HA_DASH_ATTR_LEN];
    uint8_t     x, y, w, h;
    uint8_t     page;              /* 0..HA_DASH_MAX_PAGES-1 */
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
} ha_entity_view_t;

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

#ifdef __cplusplus
}
#endif
