/**
 * states.h
 *
 * Describes the states, inputs, and transitions of the PVDX state machine.
 *
 * Created: October 9, 2026
 * Authors: Aanya K Agrawal, Thomas Ha
 */

#ifndef STATES_H
#define STATES_H

#include "globals.h"
#include "tasks/task_list.h"

#define MAX_ENABLED_TASKS 9

typedef enum { // preliminary contents; still under discussion
    // The burn wire and the other boot steps run in main() before the scheduler starts; the state machine starts in STATE_IDLE
    STATE_FIRST_BOOT,
    STATE_LOW_POWER_IDLE,
    STATE_IDLE,
    STATE_PEROVSKITE_CAPTURE,
    STATE_PICTURE_CAPTURE,
    STATE_SBAND_PASS,
    STATE_UHF_PASS,
    STATE_REFLASH,
    NUM_STATES
} state_id_t;

// The ground's power override, set by the PUSP power bits (PUSP_NOTIF_POWER_*) or the SET_PWR_MODE uplink command, whose
// u16 takes these values. AUTO goes to low power on the battery level alone; FORCE_LOW stays in low power whatever the
// battery; FORCE_HIGH acts as if the battery were fine, so that a pass can be attempted with it low. Not saved: a reset
// goes back to AUTO
typedef enum {
    AUTO = 0, // also what inputs start as
    FORCE_LOW = 1,
    FORCE_HIGH = 2,
    NUM_POWER_OVERRIDES, // not an override
} power_override_t;

/** TODO: Finalize high power override duration. */
// Duration of a FORCE_HIGH override in milliseconds before returning to AUTO.
#define POWER_FORCE_HIGH_DURATION_MS (1000u * 60u * 12u) // 12 minutes

// Transition thresholds used by states.c (here so that the state machine tests use the same values)
#define LOW_BATTERY_LEVEL 0.25       // Below 25% charge, go to low power
#define RECOVERED_BATTERY_LEVEL 0.26 // Above 26% charge, leave low power
#define REFLASH_INTERVAL_MS (1000u * 60u * 60u)
#define REFLASH_START_TIMEOUT_MS 10000       // Give up if reflash_on_enter's input update hasn't arrived by then
#define PEROVSKITE_CAPTURE_TIMEOUT_MS 300000 // Give up on a sweep that hasn't finished; a normal one takes about 90 s
// How often to take a perovskite sweep, counted from the start of the last attempt, whether or not it worked: a failed
// sweep waits for the next one instead of retrying. Sweeps go to a ring buffer in MRAM (the PEROVSKITE_SLOT_COUNT newest)
// In seconds: pdMS_TO_TICKS() multiplies by configTICK_RATE_HZ in 32 bits, so anything over about 71 minutes in ms wraps
// silently. Convert these with STATE_S_TO_TICKS() instead
#define PEROVSKITE_SUNLIGHT_INTERVAL_S (60u * 60u)     // 1 hour in sunlight
#define PEROVSKITE_ECLIPSE_INTERVAL_S (60u * 60u * 4u) // 4 hours in darkness
#define STATE_S_TO_TICKS(s) ((TickType_t)(s) * (TickType_t)configTICK_RATE_HZ)
#define PEROVSKITE_START_TIMEOUT_MS 10000 // Give up if perovskite_capture_on_enter's input update hasn't arrived by then
// Give up on a picture whose display/camera/display-off sequence hasn't finished (a command was lost, say). Covers
// display setup plus every camera attempt (CAMERA_TASK_CAPTURE_ATTEMPTS) with a wide margin
#define PICTURE_CAPTURE_TIMEOUT_MS 60000

typedef struct { // preliminary contents; still under discussion
    bool in_sunlight;
    // bool detumbling;     // ?
    float battery_level; // updated by fuel gauge task
    bool image_ready_to_display;
    bool display_active;
    bool photo_taken_for_downlink;
    bool adcs_pointing;     // ?
    bool adcs_sensor_fault; // ?
    // A sweep is saved in MRAM that hasn't been downlinked yet. Only reported (telemetry): sweeps are taken on a schedule
    // (PEROVSKITE_*_INTERVAL_S) whether or not earlier ones have been sent
    bool perovskite_data_ready_for_downlink;
    // Set by perovskite_capture_on_enter, cleared by the perovskite task once the sweep has finished (saved or not)
    bool perovskite_sweep_in_progress;
    TickType_t last_perovskite_tick; // exception: set by perovskite_capture_on_enter through LAST_PEROVSKITE_TICK_UPDATE
    // Filled in by the task manager itself; never sent as an input update
    TickType_t current_tick;
    uint32_t current_utc; // Unix time, valid if utc_valid (see utc_get())
    bool utc_valid;
    TickType_t last_transition_tick; // when the current state was entered
    TickType_t last_reflash_tick;    // exception: set by reflash_on_enter through LAST_REFLASH_TICK_UPDATE
    // Set by the UHF task while the ground has a pass open, from the pass type on its SYN (PUSP_NOTIF_SBAND_PASS). At most
    // one is set. CFDP only runs in STATE_UHF_PASS and STATE_SBAND_PASS
    bool sband_pass_pending; // UHF + S-band pass: every CFDP PDU goes down on S-band
    bool uhf_pass_pending;   // UHF-only pass
    bool reflash_in_progress;
    bool safe_to_disable_radio; // any time this is set to true, the radio should assume it might be disabled
    // TAKE_PHOTO uplinked (sent once the pass ends): take a picture at override_photo_time. Cleared by the display task
    // once the photo is taken
    bool override_take_photo;
    uint32_t override_photo_time; // Unix time to take it at, 0 for as soon as possible
    // Exception: the task manager turns FORCE_HIGH back into AUTO itself after POWER_FORCE_HIGH_DURATION_S
    power_override_t power_state_override;
    TickType_t last_power_override_tick;
} input_t;

typedef enum { // preliminary contents; still under discussion
    SUNLIGHT_STATUS_UPDATE,
    // DETUMBLING_UPDATE,
    BATTERY_LEVEL_UPDATE,
    IMAGE_READY_DISPLAY_UPDATE,
    DISPLAY_ACTIVE_UPDATE,
    PHOTO_READY_DOWNLINK_UPDATE,
    ADCS_POINTING_UPDATE,
    ADCS_SENSOR_FAULT_UPDATE,
    PEROVSKITE_READY_DOWNLINK_UPDATE,
    SBAND_PASS_PENDING_UPDATE,
    UHF_PASS_PENDING_UPDATE,
    REFLASH_PROGRESS_UPDATE,
    LAST_REFLASH_TICK_UPDATE, // sent by reflash_on_enter
    SAFE_DISABLE_RADIO_UPDATE,
    OVERRIDE_TAKE_PHOTO_UPDATE, // override_take_photo and override_photo_time
    POWER_STATE_OVERRIDE_UPDATE,
    LAST_POWER_OVERRIDE_TICK_UPDATE, /** TODO: needs to be updated by whatever sets power override state */
    PEROVSKITE_PROGRESS_UPDATE,
    LAST_PEROVSKITE_TICK_UPDATE, // sent by perovskite_capture_on_enter
    NUM_INPUT_UPDATE_OPTIONS
} input_update_t;

struct input_update_data {
    uint32_t input_update_bitmask; // bitmask of input_update_t
    input_t new_values;
};

// cursed transition_checker_t function pointer
typedef state_id_t (*transition_checker_t)(const input_t *const input);

// Runs once, in the task manager, each time a state is entered, after its task list has been applied.
// Must be short and non-blocking, and must not cause a transition itself: to change an input, send an
// input update like any other task. Newly enabled tasks have not run yet, so talk to them via commands.
typedef void (*entry_action_t)(state_id_t previous_state, const input_t *const input);

typedef struct {
    pvdx_task_t *enabled_tasks[MAX_ENABLED_TASKS];
    transition_checker_t fetch_next_state;
    entry_action_t on_enter; // NULL if the state has no entry action
} state_t;

// Filled in by init_states(); read-only after that
extern state_t mission_states[NUM_STATES];

// Must be called once before mission_states is used
void init_states(void);

#endif // STATES_H
