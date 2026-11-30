/**
 * state_machine.c
 *
 * Executes the PVDX state machine described in states.c.
 *
 * Created: October 9, 2026
 * Authors: Aanya K Agrawal
 */

#include "state_machine.h"

#include "logging.h"
#include "tasks/adcs/adcs_task.h"
#include "telemetry/telemetry.h"
#include "utc.h"

// Whether state_machine_init() has run; no transition is taken before then
static bool state_machine_initialised = false;
static state_id_t current_state = STATE_IDLE;

state_id_t state_machine_get_current_state(void) {
    return current_state;
}

// Current inputs; only written by task manager.
// TODO: battery_level starts full so that the example low-battery transitions in states.c do not
// fire before anything has reported a real value
static input_t inputs = {.battery_level = 1.0f, .power_state_override = AUTO};

// When the last FORCE_HIGH arrived: each one restarts its POWER_FORCE_HIGH_DURATION_S
static TickType_t force_high_start_tick;

// Only logged, and release builds compile logging out
[[maybe_unused]] static const char *const power_override_names[NUM_POWER_OVERRIDES] = {
    [AUTO] = "AUTO",
    [FORCE_LOW] = "FORCE_LOW",
    [FORCE_HIGH] = "FORCE_HIGH",
};

/* ---------- HELPERS ---------- */

/**
 * \fn state_machine_controls_task
 *
 * \brief Returns whether the state machine is allowed to enable/disable the given task.
 *      OS and TESTING tasks are not part of the state machine.
 */
static bool state_machine_controls_task(const pvdx_task_t *const p_task) {
    return p_task->task_type == SENSOR || p_task->task_type == ACTUATOR;
}

/**
 * \fn state_enables_task
 *
 * \brief Returns whether the given task is listed in the given state's `enabled_tasks`
 */
static bool state_enables_task(state_id_t state, const pvdx_task_t *const p_task) {
    for (size_t i = 0; i < MAX_ENABLED_TASKS; i++) {
        if (mission_states[state].enabled_tasks[i] == p_task) {
            return true;
        }
    }
    return false;
}

/**
 * \fn enter_state
 *
 * \brief Enables/disables tasks so that exactly the new state's `enabled_tasks` are running, records
 *      the new state, then runs its `on_enter` action if it has one. OS and TESTING tasks are not part
 *      of the state machine and are left alone.
 *
 * \warning every task must already have been initialised by the task manager
 */
static void enter_state(state_id_t next_state) {
#if defined(DEVBUILD) || defined(UNITTEST)
    // A state listing a task the state machine does not control (e.g. an OS task) is a mistake in states.c
    for (size_t i = 0; i < MAX_ENABLED_TASKS; i++) {
        const pvdx_task_t *const p_listed_task = mission_states[next_state].enabled_tasks[i];
        if (p_listed_task != NULL && !state_machine_controls_task(p_listed_task)) {
            warning("state_machine: state %d lists task %s, which the state machine does not control\n", next_state, p_listed_task->name);
        }
    }
#endif

    for (size_t i = 0; task_list[i] != NULL; i++) {
        pvdx_task_t *const p_task = task_list[i];
        if (!state_machine_controls_task(p_task)) {
            continue;
        }

        const bool wanted = state_enables_task(next_state, p_task);
        if (wanted && !p_task->enabled) {
            task_manager_enable_task(p_task);
        } else if (!wanted && p_task->enabled) {
            task_manager_disable_task(p_task);
        }
    }

    info("state_machine: state %d -> state %d\n", current_state, next_state);
    const state_id_t previous_state = current_state;
    current_state = next_state;
    inputs.last_transition_tick = xTaskGetTickCount();

    // Same clock as the perovskite records; 0 if the RTC can't be read
    int unix_time = 0, jd_scalar = 0;
    float jd_frac = 0.0f;
    telemetry_update_state((uint8_t)next_state, adcs_get_time(&unix_time, &jd_scalar, &jd_frac) == SUCCESS ? (uint32_t)unix_time : 0);

    if (mission_states[next_state].on_enter != NULL) {
        mission_states[next_state].on_enter(previous_state, &inputs);
    }
}

// Applies a power override from the ground (PUSP or SET_PWR_MODE). A FORCE_HIGH, even a repeated one, restarts its timer;
// state_machine_check_transition() turns it back into AUTO once that runs out
// TODO: persist FORCE_LOW / AUTO across resets: save them to MRAM here (only when they change: the ground may send the
// PUSP bits on every directive) and load them in state_machine_init(); FORCE_HIGH expiry would then go back to the saved
// mode instead of AUTO. For now every reset starts in AUTO
static void set_power_override(power_override_t mode) {
    if (mode >= NUM_POWER_OVERRIDES) {
        warning("state_machine: ignoring invalid power override %d\n", (int)mode);
        return;
    }
    if (mode == FORCE_HIGH) {
        force_high_start_tick = xTaskGetTickCount();
    }
    if (mode != inputs.power_state_override) {
        info("state_machine: power override %s -> %s\n", power_override_names[inputs.power_state_override], power_override_names[mode]);
    }
    inputs.power_state_override = mode;
}

/**
 * \fn copy_input
 *
 * \brief Copies the one input named by `update` from `p_new_values` into the task manager's inputs.
 *      This is the one place that maps an `input_update_t` onto its `input_t` field.
 *
 * \warning has no `default` case on purpose: the build fails if an `input_update_t` is added
 *      without being handled here
 */
static void copy_input(input_update_t update, const input_t *const p_new_values) {
    switch (update) {
        case SUNLIGHT_STATUS_UPDATE:
            inputs.in_sunlight = p_new_values->in_sunlight;
            break;
        case BATTERY_LEVEL_UPDATE:
            inputs.battery_level = p_new_values->battery_level;
            break;
        case IMAGE_READY_DISPLAY_UPDATE:
            inputs.image_ready_to_display = p_new_values->image_ready_to_display;
            break;
        case DISPLAY_ACTIVE_UPDATE:
            inputs.display_active = p_new_values->display_active;
            break;
        case PHOTO_READY_DOWNLINK_UPDATE:
            inputs.photo_taken_for_downlink = p_new_values->photo_taken_for_downlink;
            break;
        case ADCS_POINTING_UPDATE:
            inputs.adcs_pointing = p_new_values->adcs_pointing;
            break;
        case ADCS_SENSOR_FAULT_UPDATE:
            inputs.adcs_sensor_fault = p_new_values->adcs_sensor_fault;
            break;
        case PEROVSKITE_READY_DOWNLINK_UPDATE:
            inputs.perovskite_data_ready_for_downlink = p_new_values->perovskite_data_ready_for_downlink;
            break;
        case SBAND_PASS_PENDING_UPDATE:
            inputs.sband_pass_pending = p_new_values->sband_pass_pending;
            break;
        case UHF_PASS_PENDING_UPDATE:
            inputs.uhf_pass_pending = p_new_values->uhf_pass_pending;
            break;
        case REFLASH_PROGRESS_UPDATE:
            inputs.reflash_in_progress = p_new_values->reflash_in_progress;
            break;
        case LAST_REFLASH_TICK_UPDATE:
            inputs.last_reflash_tick = p_new_values->last_reflash_tick;
            break;
        case SAFE_DISABLE_RADIO_UPDATE:
            inputs.safe_to_disable_radio = p_new_values->safe_to_disable_radio;
            break;
        case OVERRIDE_TAKE_PHOTO_UPDATE:
            inputs.override_take_photo = p_new_values->override_take_photo;
            inputs.override_photo_time = p_new_values->override_photo_time;
            break;
        case POWER_STATE_OVERRIDE_UPDATE:
            set_power_override(p_new_values->power_state_override);
            break;
        case NUM_INPUT_UPDATE_OPTIONS:
            // Not an input; listed so that the switch covers the whole enum
            break;
    }
}

/* ---------- CALLED BY THE TASK MANAGER ---------- */

/**
 * \fn state_machine_init
 *
 * \brief Sets up the state table and enters STATE_IDLE
 *
 * \warning must be called after `task_manager_init_subtasks()`
 */
void state_machine_init(void) {
    init_states();
    enter_state(STATE_IDLE);
    state_machine_initialised = true;
}

/**
 * \fn state_machine_apply_input_update
 *
 * \brief Copies every input whose bit is set in `p_update->input_update_bitmask` from
 *      `p_update->new_values` into the task manager's inputs, then checks for a transition
 *
 * \param p_update the update carried by an OPERATION_UPDATE_STATE_INPUTS command
 */
void state_machine_apply_input_update(const input_update_data_t *const p_update) {
    if (p_update == NULL) {
        fatal("state_machine: input update with no data\n");
    }

    for (input_update_t update = 0; update < NUM_INPUT_UPDATE_OPTIONS; update++) {
        if (p_update->input_update_bitmask & INPUT_UPDATE_BIT(update)) {
            copy_input(update, &p_update->new_values);
        }
    }

    state_machine_check_transition();
}

/**
 * \fn state_machine_check_transition
 *
 * \brief Asks the current state's transition function which state to be in, and moves there if it
 *      differs. Called once per task manager loop so that time-based transitions fire without an
 *      input update.
 */
void state_machine_check_transition(void) {
    if (!state_machine_initialised) {
        warning("state_machine: transition check attempted before state_machine_init()\n");
        return;
    }

    // Inputs the task manager knows itself are filled in here rather than sent as updates
    inputs.current_tick = xTaskGetTickCount();
    if (inputs.power_state_override == FORCE_HIGH &&
        inputs.current_tick - force_high_start_tick >= (TickType_t)POWER_FORCE_HIGH_DURATION_S * configTICK_RATE_HZ) {
        info("state_machine: FORCE_HIGH expired, power override back to AUTO\n");
        inputs.power_state_override = AUTO;
    }
    inputs.utc_valid = utc_get(&inputs.current_utc) == SUCCESS;
    telemetry_update_state_inputs(&inputs);

    const state_id_t next_state = mission_states[current_state].fetch_next_state(&inputs);
    if (next_state >= NUM_STATES) {
        fatal("state_machine: state %d asked to move to invalid state %d\n", current_state, next_state);
    }

    if (next_state != current_state) {
        enter_state(next_state);
    }
}

/* ---------- CALLED BY ANY TASK ---------- */

/**
 * \fn get_state_input_update_command
 *
 * \brief Builds the command that tells the task manager a task's state machine inputs have changed
 *
 * \param p_update the inputs this task owns. Must be static: the task manager reads it later,
 *      from its own task. Each task keeps ONE of these, whose bitmask lists the inputs that task
 *      owns and never changes afterwards; the task only edits `new_values` and sends again:
 *
 *          static input_update_data_t arducam_inputs = {
 *              .input_update_bitmask = INPUT_UPDATE_BIT(PHOTO_READY_DOWNLINK_UPDATE),
 *          };
 *
 *          arducam_inputs.new_values.photo_taken_for_downlink = true;
 *          command_t cmd = get_state_input_update_command(&arducam_inputs);
 *          enqueue_command(&cmd);
 *
 * \returns command_t command structure
 */
command_t get_state_input_update_command(input_update_data_t *const p_update) {
    return (command_t){
        .target = p_task_manager_task,
        .operation = OPERATION_UPDATE_STATE_INPUTS,
        .data.state_input_update_data = p_update,
        .data_type = CMD_STATE_INPUT_UPDATE,
        .result = NO_STATUS_RETURN,
    };
}
