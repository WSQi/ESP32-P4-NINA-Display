#pragma once

/**
 * @file spotify_presence_logic.h
 * @brief Pure presence classifier + account-eligibility rules.
 *
 * Kept free of ESP-IDF/FreeRTOS/NVS dependencies so the rules can be unit
 * tested on the host. The stateful module (spotify_presence.c) owns fetching,
 * caching and NVS/auth side effects.
 */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SPOTIFY_PRESENCE_UNBOUND = 0,  /* no entity configured: always eligible */
    SPOTIFY_PRESENCE_HOME,
    SPOTIFY_PRESENCE_AWAY,
    SPOTIFY_PRESENCE_UNKNOWN,      /* no fresh sample / unavailable / error */
} spotify_presence_state_t;

/** One account slot as seen by the selection rules. */
typedef struct {
    bool authorized;                /* slot has stored tokens */
    bool bound;                     /* slot has a presence entity */
    spotify_presence_state_t state; /* last classified state */
    bool fresh;                     /* sample is within the freshness window */
} spotify_presence_slot_snapshot_t;

/**
 * Classify one HA state string for @p entity.
 *
 * @param entity   HA entity id, e.g. "person.alex"
 * @param state    HA state, e.g. "home", "not_home", "on", "Work"
 * @param expected Optional configured state ("" = auto by domain)
 *
 * Auto mode: person/device_tracker -> "home"; binary_sensor/input_boolean ->
 * "on"; any other domain -> "home". Comparison is case-insensitive.
 * "unknown", "unavailable" and empty values classify as UNKNOWN.
 */
spotify_presence_state_t spotify_presence_classify_state(const char *entity,
                                                         const char *state,
                                                         const char *expected);

/** True when the slot may be active: unbound, or bound + fresh HOME. */
bool spotify_presence_slot_eligible(const spotify_presence_slot_snapshot_t *slot);

/** First eligible slot in slot order, or -1. */
int spotify_presence_pick_first_eligible(const spotify_presence_slot_snapshot_t *slots,
                                         int count);

/** Result of the account-selection policy. */
typedef struct {
    int  switch_to;   /* -1 = keep the current selection */
    bool suspend;     /* true = no eligible account; pause Spotify */
} spotify_presence_decision_t;

/**
 * Account-selection policy used after a presence update.
 *
 * @param active            current slot index
 * @param slots             per-slot snapshots (authorized/bound/state/fresh)
 * @param count             slot count
 * @param may_switch_away   true once the active bound slot is confirmed away or
 *                          its unknown grace has expired. False keeps the
 *                          current selection during the initial/stale grace.
 * @param out               decision (never NULL)
 *
 * The active slot is kept whenever it is eligible. Otherwise, if switching is
 * allowed, the first eligible slot wins; if none is eligible, Spotify pauses.
 */
void spotify_presence_decide(int active,
                             const spotify_presence_slot_snapshot_t *slots,
                             int count,
                             bool may_switch_away,
                             spotify_presence_decision_t *out);

#ifdef __cplusplus
}
#endif
