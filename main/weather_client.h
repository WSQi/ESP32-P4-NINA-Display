#pragma once

/**
 * @file weather_client.h
 * @brief Provider-abstracted HTTP weather client with mutex-protected data.
 *
 * Supports OpenWeatherMap 2.5, Open-Meteo, and Weather Underground.
 * Data is polled on a dedicated FreeRTOS task and made available
 * via weather_client_get_data() under mutex protection.
 */

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float   temp_current;
    float   temp_high;
    float   temp_low;
    float   humidity;
    float   dew_point;
    float   wind_speed;
    float   wind_dir_deg;   /* direction the wind comes FROM, 0..360 */
    char    wind_dir[4];
    float   uv_index;
    char    condition[32];

    /* Rolling 12-hour window starting at the current local hour: current
     * hour + next 11. Used by the combined clock chart and the header range
     * bar. hourly_prob is -1 when the provider has no probability field. */
    #define WEATHER_WINDOW_HOURS 12
    float   hourly_temps[WEATHER_WINDOW_HOURS];
    uint8_t hourly_hours[WEATHER_WINDOW_HOURS];
    float   hourly_precip[WEATHER_WINDOW_HOURS];
    int     hourly_prob[WEATHER_WINDOW_HOURS];
    bool    hourly_valid;

    /* 15-minute precipitation nowcast. rain_eta_min is -1 when the next
     * 60 minutes are dry, 0 for rain now, otherwise 15/30/45/60. */
    int     chance_today;     /* today's max precipitation probability, -1 unknown */
    float   precip_now;       /* mm/h in the current 15-minute interval */
    float   precip_next;      /* mm/h in the first wet future slot */
    int     rain_eta_min;
    bool    precip_valid;     /* nowcast fields available */
    bool    nowcast_valid;    /* provider has minute-scale data (Open-Meteo) */
    bool    valid;
    int64_t last_update_ts;
} weather_data_t;

/** Initialise internal state (creates mutex). Call once before start. */
void weather_client_init(void);

/** Spawn the weather poll task. Call after WiFi init. */
void weather_client_start(void);

/** Copy current weather data into *out under mutex. */
void weather_client_get_data(weather_data_t *out);

/** Returns true if cached data is valid (successful fetch completed). */
bool weather_client_has_valid_data(void);

/** Wake the poll task immediately for an out-of-cycle refresh. */
void weather_client_force_refresh(void);

/** Clear cached weather data (marks invalid). Call when provider changes. */
void weather_client_invalidate(void);
