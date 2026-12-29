/**
 * states.c
 *
 * Describes the states, inputs, and transitions of the PVDX state machine. The task manager
 * carries out the actual execution of state transitions.
 *
 * Created: October 9, 2026
 * Authors: Aanya K Agrawal, Thomas Ha
 */

#include "states.h"

#include "cmd_dispatcher.h"
#include "display_task.h"
#include "logging.h"
#include "perovskite_task.h"
#include "reflash_task.h"
#include "state_machine.h"
#include "task_list.h"

// TRANSITIONS
// The thresholds (LOW_BATTERY_LEVEL, REFLASH_INTERVAL_MS, ...) are in states.h

// How long the state machine has been in its current state
static TickType_t ticks_in_state(const input_t *const input) {
    return input->current_tick - input->last_transition_tick;
}

// Placeholder for states whose transitions have not been written yet: go straight back to idle
static state_id_t unimplemented_next_state(const input_t *const input) {
    return STATE_IDLE;
}

// Whether a TAKE_PHOTO override is due: its time has come, or UTC isn't known (then it's taken as soon as possible, see
// picture_capture_on_enter())
static bool photo_override_due(const input_t *const input) {
    if (!input->override_take_photo)
        return false;
    return !input->utc_valid || input->override_photo_time == 0 || (int32_t)(input->current_utc - input->override_photo_time) >= 0;
}

// Whether to go to low power: the battery is low, unless the ground's power override says otherwise
static bool power_low(const input_t *const input) {
    if (input->power_state_override == FORCE_LOW)
        return true;
    if (input->power_state_override == FORCE_HIGH)
        return false;
    return input->battery_level < LOW_BATTERY_LEVEL;
}

// Whether to leave low power: the battery has recovered, unless the ground's power override says otherwise
static bool power_recovered(const input_t *const input) {
    if (input->power_state_override == FORCE_LOW)
        return false;
    if (input->power_state_override == FORCE_HIGH)
        return true;
    return input->battery_level > RECOVERED_BATTERY_LEVEL;
}

_Static_assert(PEROVSKITE_ECLIPSE_INTERVAL_S <= UINT32_MAX / configTICK_RATE_HZ / 2u, "perovskite interval must fit a tick count");

// Whether a perovskite sweep is due: PEROVSKITE_SUNLIGHT_INTERVAL_S since the last attempt in sunlight,
// PEROVSKITE_ECLIPSE_INTERVAL_S in darkness. Counted from the last attempt, so a failed sweep isn't retried before then
static bool perovskite_sweep_due(const input_t *const input) {
    const TickType_t interval = STATE_S_TO_TICKS(input->in_sunlight ? PEROVSKITE_SUNLIGHT_INTERVAL_S : PEROVSKITE_ECLIPSE_INTERVAL_S);
    return input->current_tick - input->last_perovskite_tick >= interval;
}

static state_id_t low_power_idle_next_state(const input_t *const input) {
    if (power_recovered(input))
        return STATE_IDLE;
    return STATE_LOW_POWER_IDLE;
}

static state_id_t idle_next_state(const input_t *const input) {
    /** TODO: Determine priority of transitions */
    if (power_low(input))
        return STATE_LOW_POWER_IDLE;
    if (input->uhf_pass_pending)
        return STATE_UHF_PASS;
    if (input->sband_pass_pending)
        return STATE_SBAND_PASS;
    if ((!input->photo_taken_for_downlink && input->in_sunlight) || photo_override_due(input))
        return STATE_PICTURE_CAPTURE;
    if (perovskite_sweep_due(input))
        return STATE_PEROVSKITE_CAPTURE;
    if (input->current_tick - input->last_reflash_tick > pdMS_TO_TICKS(REFLASH_INTERVAL_MS))
        return STATE_REFLASH;
    return STATE_IDLE;
}

// Stays until the perovskite task reports the sweep finished, whether it was saved or not: the next one waits for
// perovskite_sweep_due(). Low power, a pass and the timeout end it early; leaving suspends the perovskite task, which
// stops at a safe point and keeps no partial sweep. Every exit goes back to IDLE
static state_id_t perovskite_capture_next_state(const input_t *const input) {
    if (power_low(input) || input->uhf_pass_pending || input->sband_pass_pending)
        return STATE_IDLE;
    // perovskite_capture_on_enter's input update goes through the command queue, so it may not have been applied yet.
    // Until it has, perovskite_sweep_in_progress is still false from the last sweep; wait rather than leaving
    if (input->last_perovskite_tick != input->last_transition_tick) {
        if (ticks_in_state(input) >= pdMS_TO_TICKS(PEROVSKITE_START_TIMEOUT_MS))
            return STATE_IDLE; // the update was lost, so the attempt wasn't recorded: IDLE will come back here
        return STATE_PEROVSKITE_CAPTURE;
    }
    if (!input->perovskite_sweep_in_progress)
        return STATE_IDLE;
    if (ticks_in_state(input) >= pdMS_TO_TICKS(PEROVSKITE_CAPTURE_TIMEOUT_MS))
        return STATE_IDLE;
    return STATE_PEROVSKITE_CAPTURE;
}

// The display task clears override_take_photo in the same input update that sets photo_taken_for_downlink. Waiting for
// both matters for an override: an earlier photo still waiting for downlink already has photo_taken_for_downlink set
// (the override replaces that photo). The photo is taken even if the display can't show the image, and the camera
// retries a failed capture itself; a capture that fails every attempt still counts as taken. Low power, a pass and the
// timeout end the state without a photo, so IDLE takes it later; leaving suspends the camera, which abandons any capture
// in progress, and the display, which turns the OLED off. Every exit goes back to IDLE, which then picks low power or
// the pass (hub and spoke)
static state_id_t picture_capture_next_state(const input_t *const input) {
    if (power_low(input) || input->uhf_pass_pending || input->sband_pass_pending)
        return STATE_IDLE;
    if (input->photo_taken_for_downlink && !input->override_take_photo)
        return STATE_IDLE;
    if (ticks_in_state(input) >= pdMS_TO_TICKS(PICTURE_CAPTURE_TIMEOUT_MS))
        return STATE_IDLE;
    return STATE_PICTURE_CAPTURE;
}

// Both pass states stay until the UHF task ends the pass, and move straight to the other one if a SYN changes the pass
// type (going through IDLE would suspend CFDP and drop its transaction). Leaving suspends CFDP, which first drops its
// transaction and powers S-band off (cfdp_prepare_suspend()). The S-band transmitter is the biggest load, so an S-band
// pass also ends on low power; the ground can keep it going with the FORCE_HIGH power override
static state_id_t sband_pass_next_state(const input_t *const input) {
    if (power_low(input))
        return STATE_LOW_POWER_IDLE;
    if (input->uhf_pass_pending)
        return STATE_UHF_PASS;
    if (!input->sband_pass_pending)
        return STATE_IDLE;
    return STATE_SBAND_PASS;
}

static state_id_t uhf_pass_next_state(const input_t *const input) {
    if (input->sband_pass_pending)
        return STATE_SBAND_PASS;
    if (!input->uhf_pass_pending)
        return STATE_IDLE;
    return STATE_UHF_PASS;
}

static state_id_t reflash_next_state(const input_t *const input) {
    // reflash_on_enter's input update goes through the command queue, so it may not have been applied yet. Until it
    // has, reflash_in_progress is still false from before; wait rather than going straight back to IDLE.
    if (input->last_reflash_tick != input->last_transition_tick) {
        if (ticks_in_state(input) >= pdMS_TO_TICKS(REFLASH_START_TIMEOUT_MS))
            return STATE_IDLE; // the update was lost; IDLE will come back here and try again
        return STATE_REFLASH;
    }
    if (!input->reflash_in_progress)
        return STATE_IDLE;
    return STATE_REFLASH;
}

// ENTRY ACTIONS
// Run by the task manager after the new state's tasks have been enabled; see entry_action_t

static void idle_on_enter(state_id_t previous_state, const input_t *const input) {
    if (input->power_state_override == FORCE_HIGH) {
        if (input->current_tick - input->last_power_override_tick >= pdMS_TO_TICKS(POWER_FORCE_HIGH_DURATION_MS)) {
            static input_update_data_t enter_auto_power = {
                .input_update_bitmask = INPUT_UPDATE_BIT(POWER_STATE_OVERRIDE_UPDATE),
                .new_values = {.power_state_override = AUTO}
            };
            command_t cmd = get_state_input_update_command(&enter_auto_power);
            const status_t status = enqueue_command(&cmd);
            if (status != SUCCESS) {
                warning("states: failed to enqueue power state override update (status %d)\n", status);
            }
        }
    }
}

// Initialises the display, then puts the student picture on it. The display task runs its commands in
// order, so the image is only drawn once initialisation has finished.
static void picture_capture_on_enter(state_id_t previous_state, const input_t *const input) {
    if (input->override_take_photo && !input->utc_valid && input->override_photo_time != 0) {
        warning("states: UTC not set, taking the TAKE_PHOTO picture now instead of at %lu\n", (unsigned long)input->override_photo_time);
    }

    command_t init_cmd = get_display_init_command();
    status_t status = enqueue_command(&init_cmd);
    if (status != SUCCESS) {
        // Carry on: the display task photographs the display even if it can't show the image (photograph_display())
        warning("states: failed to enqueue display init command (status %d)\n", status);
    }

    // The student's picture uplinked and saved in MRAM (display_store_image()), or the PVDX logo if none has been saved
    command_t image_cmd = get_display_stored_image_command();
    status = enqueue_command(&image_cmd);
    if (status != SUCCESS) {
        warning("states: failed to enqueue student picture display command (status %d)\n", status);
    }
}

// Marks a reflash as started and records when, so that IDLE waits another REFLASH_INTERVAL_MS before the next one.
// The entry tick is used as the reflash tick so that reflash_next_state can tell when this update has been applied.
static void reflash_on_enter(state_id_t previous_state, const input_t *const input) {
    // Must be static: the task manager reads it later, when the command comes back round to it
    static input_update_data_t reflash_inputs = {
        .input_update_bitmask = INPUT_UPDATE_BIT(REFLASH_PROGRESS_UPDATE) | INPUT_UPDATE_BIT(LAST_REFLASH_TICK_UPDATE),
    };

    reflash_inputs.new_values.reflash_in_progress = true;
    reflash_inputs.new_values.last_reflash_tick = input->last_transition_tick;

    command_t cmd = get_state_input_update_command(&reflash_inputs);
    const status_t status = enqueue_command(&cmd);
    if (status != SUCCESS) {
        // reflash_next_state gives up after REFLASH_START_TIMEOUT_MS, and IDLE then tries again
        warning("states: failed to enqueue reflash input update (status %d)\n", status);
        return; // Do not start a scan whose start update could not be queued.
    }

    // Queue the start update first so it precedes any completion, even for NO_MRAM.
    command_t scan = get_reflash_check_command();
    const status_t scan_status = enqueue_command(&scan);
    if (scan_status != SUCCESS) {
        warning("states: failed to enqueue reflash scan command (status %d)\n", scan_status);
        // Nothing is running; clear the progress flag using the normal completion path.
        reflash_report_completion();
    }
}

// Records the attempt, so that IDLE waits a whole interval before the next one even if this one fails, then starts the
// sweep. As with reflash_on_enter, the entry tick is used so that perovskite_capture_next_state can tell when the update
// has been applied
static void perovskite_capture_on_enter(state_id_t previous_state, const input_t *const input) {
    // Must be static: the task manager reads it later, when the command comes back round to it
    static input_update_data_t perovskite_start_inputs = {
        .input_update_bitmask = INPUT_UPDATE_BIT(PEROVSKITE_PROGRESS_UPDATE) | INPUT_UPDATE_BIT(LAST_PEROVSKITE_TICK_UPDATE),
    };
    perovskite_start_inputs.new_values.perovskite_sweep_in_progress = true;
    perovskite_start_inputs.new_values.last_perovskite_tick = input->last_transition_tick;

    command_t update = get_state_input_update_command(&perovskite_start_inputs);
    status_t status = enqueue_command(&update);
    if (status != SUCCESS) {
        // perovskite_capture_next_state gives up after PEROVSKITE_START_TIMEOUT_MS, and IDLE then tries again
        warning("states: failed to enqueue perovskite start update (status %d)\n", status);
    }

    command_t cmd = get_perovskite_sweep_command();
    status = enqueue_command(&cmd);
    if (status != SUCCESS) {
        // The attempt still counts: the state ends at PEROVSKITE_CAPTURE_TIMEOUT_MS, then waits for the next sweep
        warning("states: failed to enqueue perovskite sweep command (status %d)\n", status);
    }
}

// STATES
// OS tasks are always on and never listed. ADCS and the UHF radio run in every state too: the radio task also calibrates
// the RTC that ADCS takes its time from.

state_t mission_states[NUM_STATES];

// The table is filled in at startup rather than at build time so that it can use the p_..._task pointers
void init_states(void) {
    // TODO: remove once every state has its own line below. Until then, a state that is not set up
    // runs only the always-on tasks and goes straight back to idle.
    // The fuel gauge task runs in every state: it supplies battery_level, which LOW_POWER_IDLE needs to recover.
    for (state_id_t state = 0; state < NUM_STATES; state++) {
        mission_states[state] =
            (state_t){.enabled_tasks = {p_fuel_gauge_task, p_adcs_task, p_uhf_radio_task},
                      .fetch_next_state = unimplemented_next_state};
    }

    // TODO: the thermistor task is a SENSOR task but no state lists it yet, so the state machine suspends it on entering
    // STATE_IDLE and it never runs (no heater control). Add p_thermistor_task to the states that need it.
    // CFDP only runs in the pass states: transactions only live as long as a pass anyway
    mission_states[STATE_UHF_PASS] =
        (state_t){.enabled_tasks = {p_fuel_gauge_task, p_adcs_task, p_uhf_radio_task, p_cfdp_task},
                  .fetch_next_state = uhf_pass_next_state};
    mission_states[STATE_REFLASH] =
        (state_t){.enabled_tasks = {p_fuel_gauge_task, p_adcs_task, p_uhf_radio_task, p_cfdp_task, p_reflash_task},
                  .fetch_next_state = reflash_next_state,
                  .on_enter = reflash_on_enter};
    mission_states[STATE_IDLE] =
        (state_t){.enabled_tasks = {p_fuel_gauge_task, p_adcs_task, p_uhf_radio_task},
                  .fetch_next_state = idle_next_state,
                  .on_enter = idle_on_enter};
    mission_states[STATE_PEROVSKITE_CAPTURE] =
        (state_t){.enabled_tasks = {p_fuel_gauge_task, p_adcs_task, p_uhf_radio_task, p_perovskite_task},
                  .fetch_next_state = perovskite_capture_next_state,
                  .on_enter = perovskite_capture_on_enter};
    mission_states[STATE_PICTURE_CAPTURE] =
        (state_t){.enabled_tasks = {p_fuel_gauge_task, p_adcs_task, p_uhf_radio_task, p_display_task, p_camera_task},
                  .fetch_next_state = picture_capture_next_state,
                  .on_enter = picture_capture_on_enter};
    mission_states[STATE_SBAND_PASS] =
        (state_t){.enabled_tasks = {p_fuel_gauge_task, p_adcs_task, p_uhf_radio_task, p_cfdp_task},
                  .fetch_next_state = sband_pass_next_state};
    mission_states[STATE_LOW_POWER_IDLE] =
        (state_t){.enabled_tasks = {p_fuel_gauge_task, p_adcs_task, p_uhf_radio_task},
                  .fetch_next_state = low_power_idle_next_state};
}
