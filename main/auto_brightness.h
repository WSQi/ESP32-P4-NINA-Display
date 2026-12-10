#pragma once

/**
 * @file auto_brightness.h
 * @brief Runtime automatic-brightness scheduler.
 *
 * Evaluates the rule blob (brightness_rules.h) against the local clock, the
 * HA light-sensor watch value or the solar elevation, and drives the backlight
 * through nina_set_backlight(). Runs from the UI loop; never writes NVS.
 *
 * Manual brightness changes (web slider, settings hub, MQTT, control API) must
 * call auto_brightness_note_manual() so the scheduler does not fight the user
 * for the configured override window.
 */

#include <stdbool.h>
#include <stdint.h>

#include "brightness_rules.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool     enabled;
    int      class_id;          /* br_class_t */
    int      active_rule;       /* index or -1 */
    int      target_level;      /* user scale 0..100 */
    int      target_actual;     /* actual backlight % after the floor */
    int      applied_actual;    /* last value written */
    bool     sensor_valid;      /* fresh sample present */
    float    sensor_lux;
    int64_t  sensor_age_ms;
    int      override_remaining_s;
    bool     sleeping;          /* screen_asleep currently owns the backlight */
} auto_brightness_status_t;

/** Parse the saved blob and prime the watch entity. Idempotent; safe at boot. */
void auto_brightness_init(void);

/** Re-read the blob after POST /api/brightness-config and apply immediately. */
void auto_brightness_reload(void);

/** Evaluate (self-throttled) and apply. Call once per UI-loop iteration. */
void auto_brightness_tick(void);

/** Manual brightness change: pause automatic changes for override_min. */
void auto_brightness_note_manual(void);

/** Clear the manual override and apply the current rule now. */
void auto_brightness_resume(void);

/** Apply the current evaluation now; returns the matched rule index (-1 none). */
int auto_brightness_test_apply(void);

/** Copy the live parsed config (thread-safe). */
void auto_brightness_copy_config(br_config_t *out);

/** This panel's lowest safe actual backlight percentage. */
int auto_brightness_hw_floor(void);

/** Fill the web/admin status snapshot. */
void auto_brightness_get_status(auto_brightness_status_t *out);

/** Set the backlight through the configured actual-duty floor. Single writer
 *  for the panel backlight; updates the applied-level bookkeeping. */
void nina_set_backlight(int level);

/** Restore the backlight after screen sleep: the scheduler target when auto is
 *  enabled, otherwise the saved manual brightness. */
void nina_wake_backlight(void);

#ifdef __cplusplus
}
#endif
