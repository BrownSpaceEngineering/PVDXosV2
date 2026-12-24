/**
 * perovskite_task.c
 *
 * Measures the perovskite pixels: on each OPERATION_PEROVSKITE_SWEEP, steps every pixel through
 * the sampling resolution's number of voltages (perovskite_set_step_count()), logs and records the current at each
 * step, and saves the sweep to MRAM.
 *
 * A sweep takes about 90 s: each step waits out two INA226 conversions, see ina226_wait_for_fresh_conversion().
 */

#include "perovskite_task.h"

#include <stddef.h>
#include <string.h>

#include "checks/device_checks.h"
#include "cmd_dispatcher.h"
#include "drivers/mram/mram_map.h"
#include "drivers/pmb/ina226.h"
#include "drivers/pmb/pvd_dac.h"
#include "logging.h"
#include "os_delay.h"
#include "semphr.h"
#include "state_machine.h"
#include "task_list.h"
#include "utc.h"
#include "watchdog_task.h"

#define PEROVSKITE_SETTLE_MS 5U                                             // Opamp settling time after a DAC step
#define PEROVSKITE_CONVERSION_TIMEOUT_MS (4U * INA226_CONVERSION_PERIOD_MS) // Two conversions plus margin
// Tries at a step, and at selecting a pixel, before it counts as failed: an I2C transfer on the board can fail now and
// then (on the flat sat, failed steps and fuel gauge bus errors within 2 s of a UHF beacon burst starting, soak
// 20261221T200604Z; a pixel select that failed once lost all 64 of its steps, soak 20261221T201857Z)
#define PEROVSKITE_I2C_ATTEMPTS 2U
// A pixel whose steps keep failing (after their retries) gives up on the rest of its steps, recorded as
// PEROVSKITE_SAMPLE_INVALID: with the measurement chain dead (an INA226 that never converts, say) each step waits out
// its conversion timeouts, and 16 x 64 of them would run past PEROVSKITE_CAPTURE_TIMEOUT_MS, so the sweep would never
// finish (2026-12-22 bench, INA226 no_cvrf). Isolated failures, such as one during a UHF transmission, don't add up
#define PEROVSKITE_MAX_FAILURES_IN_A_ROW 4U
// Wait before trying the hardware setup again: longer than one UHF frame on the air (about 175 ms), so a setup that
// failed during a burst isn't tried again inside it (soak 20261221T210912Z: the setup and the device check both
// failed in one beacon burst, and the perovskite board was disabled for five minutes)
#define PEROVSKITE_INIT_RETRY_MS 250U
// Longest a sweep goes between watchdog check-ins, a tenth of the task's 10 s watchdog limit. By time, not steps: a
// failing step waits out its conversion timeout (soak 20261221T214446Z: with the INA226's conversion-ready flag stuck,
// 16 steps took 10.4 s, and the watchdog reset the board)
#define PEROVSKITE_CHECKIN_MS 1000U

_Static_assert(MRAM_RECORD_OVERHEAD + sizeof(perovskite_sweep_t) <= PEROVSKITE_SLOT_SIZE, "a sweep must fit its slot");
_Static_assert(PEROVSKITE_SLOT_SIZE *PEROVSKITE_SLOT_COUNT <= MRAM_PEROVSKITE_SIZE, "sweeps must fit their MRAM region");

static volatile bool stop_requested = false;
static StaticSemaphore_t stop_ack_storage;
static SemaphoreHandle_t stop_ack;

static bool hardware_ready = false;
static bool slots_scanned = false; // Whether next_slot and next_sequence have been found from MRAM
static uint8_t next_slot = 0;
static uint32_t next_sequence = 0;

static perovskite_sweep_t sweep; // The sweep being measured, or a saved one while scanning the slots

static volatile uint16_t step_count = PEROVSKITE_STEP_COUNT; // Sampling resolution, see perovskite_set_step_count()

void perovskite_set_step_count(uint32_t requested) {
    uint32_t clamped = requested;
    if (clamped < PEROVSKITE_MIN_STEP_COUNT) {
        clamped = PEROVSKITE_MIN_STEP_COUNT;
    } else if (clamped > PEROVSKITE_STEP_COUNT) {
        clamped = PEROVSKITE_STEP_COUNT;
    }
    if (clamped != requested) {
        warning("perovskite: Sampling resolution %lu out of range, using %lu\n", (unsigned long)requested, (unsigned long)clamped);
    }
    step_count = (uint16_t)clamped;
    info("perovskite: Sampling resolution set to %lu steps\n", (unsigned long)clamped);
}

// The state machine input this task owns (static: the task manager reads it after the command is sent)
static input_update_data_t perovskite_inputs = {
    .input_update_bitmask = INPUT_UPDATE_BIT(PEROVSKITE_READY_DOWNLINK_UPDATE),
};

/* ---------- TASK LIFECYCLE ---------- */

QueueHandle_t init_perovskite(void) {
    stop_ack = xSemaphoreCreateBinaryStatic(&stop_ack_storage);
    if (stop_ack == NULL) {
        fatal("perovskite: Failed to create lifecycle acknowledgement semaphore!\n");
    }
    QueueHandle_t queue = xQueueCreateStatic(PEROVSKITE_QUEUE_LENGTH, COMMAND_QUEUE_ITEM_SIZE,
                                             perovskite_mem.perovskite_command_queue_buffer, &perovskite_mem.perovskite_task_queue);
    if (queue == NULL) {
        fatal("perovskite: Failed to create command queue!\n");
    }
    return queue;
}

bool perovskite_stop_requested(void) {
    return stop_requested;
}

bool perovskite_prepare_suspend(void) {
    if (stop_ack == NULL) {
        return false;
    }
    // Drain the previous handshake before publishing a new request.
    (void)xSemaphoreTake(stop_ack, 0);
    stop_requested = true;
    return xSemaphoreTake(stop_ack, pdMS_TO_TICKS(3000)) == pdTRUE;
}

void perovskite_prepare_resume(void) {
    // Drop late queue writes from producers that passed admission before disable.
    xQueueReset(p_perovskite_task->command_queue);
    stop_requested = false;
}

void perovskite_park_if_stopped(void) {
    if (!perovskite_stop_requested()) {
        return;
    }

    // Only called by main_perovskite, between sweeps, so the circuit is idle and the buses are free.
    xQueueReset(p_perovskite_task->command_queue);
    xSemaphoreGive(stop_ack);
    // Never self-suspend: the manager could resume us just before a self-suspend.
    while (perovskite_stop_requested()) {
        os_delay_ms(1);
    }
}

static TickType_t last_checkin_tick;

void perovskite_checkin(void) {
    last_checkin_tick = xTaskGetTickCount();
    command_t cmd_checkin = get_watchdog_checkin_command(p_perovskite_task);
    if (should_checkin(p_perovskite_task) && enqueue_command(&cmd_checkin) != SUCCESS) {
        warning("perovskite: Failed to enqueue watchdog checkin command\n");
    }
}

command_t get_perovskite_sweep_command(void) {
    return (command_t){
        .target = p_perovskite_task,
        .operation = OPERATION_PEROVSKITE_SWEEP,
        .data = {0},
        .data_type = CMD_DATA_NONE,
        .result = PROCESSING,
    };
}

/* ---------- MRAM ---------- */

#ifndef NO_MRAM
static uint32_t perovskite_slot_offset(uint8_t slot) {
    return (uint32_t)slot * PEROVSKITE_SLOT_SIZE;
}
#endif

status_t perovskite_load_sweep(uint8_t slot, perovskite_sweep_t *p_sweep) {
    if (slot >= PEROVSKITE_SLOT_COUNT) {
        return ERROR_BAD_ARGS;
    }
#ifdef NO_MRAM
    (void)p_sweep;
    return ERROR_READ_FAILED;
#else
    if (!mram_record_load(MRAM_REGION_PEROVSKITE, perovskite_slot_offset(slot), p_sweep, sizeof(*p_sweep))) {
        return ERROR_READ_FAILED;
    }
    return SUCCESS;
#endif
}

status_t perovskite_sweep_mram_offset(uint8_t slot, uint32_t *p_offset) {
    if (slot >= PEROVSKITE_SLOT_COUNT) {
        return ERROR_BAD_ARGS;
    }
#ifdef NO_MRAM
    (void)p_offset;
    return ERROR_READ_FAILED;
#else
    if (!mram_record_payload_offset(MRAM_REGION_PEROVSKITE, perovskite_slot_offset(slot), sizeof(perovskite_sweep_t), p_offset)) {
        return ERROR_READ_FAILED;
    }
    return SUCCESS;
#endif
}

uint8_t perovskite_sweep_slots_oldest_first(uint8_t slots[PEROVSKITE_SLOT_COUNT]) {
#ifdef NO_MRAM
    (void)slots;
    return 0;
#else
    uint32_t sequences[PEROVSKITE_SLOT_COUNT];
    uint8_t count = 0;
    for (uint8_t slot = 0; slot < PEROVSKITE_SLOT_COUNT; slot++) {
        uint32_t offset;
        uint32_t sequence;
        if (perovskite_sweep_mram_offset(slot, &offset) != SUCCESS ||
            !mram_region_read(MRAM_REGION_PEROVSKITE, offset + offsetof(perovskite_sweep_t, sequence), &sequence, sizeof(sequence))) {
            continue;
        }
        // Insertion sort by sequence: at most PEROVSKITE_SLOT_COUNT entries
        uint8_t i = count++;
        while (i > 0 && sequences[i - 1] > sequence) {
            sequences[i] = sequences[i - 1];
            slots[i] = slots[i - 1];
            i--;
        }
        sequences[i] = sequence;
        slots[i] = slot;
    }
    return count;
#endif
}

/**
 * Finds where the next sweep goes, from the sequence numbers already in MRAM: the slot after the newest sweep, which
 * holds the oldest. Uses the sweep buffer, so it must not run during a sweep.
 */
static status_t perovskite_scan_slots(void) {
#if defined(PEROVSKITE_LOG_ONLY) || defined(NO_MRAM)
    info("perovskite: PEROVSKITE_LOG_ONLY or NO_MRAM is set, sweeps are logged but not saved to MRAM\n");
    slots_scanned = true;
    return SUCCESS;
#else
    bool found = false;
    uint32_t newest_sequence = 0;
    uint8_t newest_slot = 0;

    for (uint8_t slot = 0; slot < PEROVSKITE_SLOT_COUNT; slot++) {
        if (perovskite_stop_requested()) {
            return ERROR_TASK_DISABLED;
        }
        if (perovskite_load_sweep(slot, &sweep) == SUCCESS && (!found || sweep.sequence > newest_sequence)) {
            found = true;
            newest_sequence = sweep.sequence;
            newest_slot = slot;
        }
    }

    next_slot = found ? (newest_slot + 1U) % PEROVSKITE_SLOT_COUNT : 0;
    next_sequence = found ? newest_sequence + 1U : 0;
    slots_scanned = true;
    info("perovskite: next sweep is #%lu in MRAM slot %u\n", (unsigned long)next_sequence, next_slot);
    return SUCCESS;
#endif
}

static status_t perovskite_save_sweep(void) {
#if defined(PEROVSKITE_LOG_ONLY) || defined(NO_MRAM)
    return SUCCESS;
#else
    if (!mram_record_save(MRAM_REGION_PEROVSKITE, perovskite_slot_offset(next_slot), &sweep, sizeof(sweep))) {
        return ERROR_WRITE_FAILED;
    }
    return SUCCESS;
#endif
}

/* ---------- MEASUREMENT ---------- */

// Called only by the perovskite task, after the scheduler starts. Retried on the next sweep after any failure.
static status_t perovskite_init_hardware(void) {
    status_t status = ina226_init();
    if (status != SUCCESS) {
        return status;
    }
    // Also brings up the MCP23017, and leaves every pixel grounded
    if ((status = adg734_init()) != SUCCESS) {
        return status;
    }
    return pvd_dac_init();
}

static void perovskite_idle_circuit(void) {
    if (pvd_dac_set_code(0) != SUCCESS || adg734_deselect_all() != SUCCESS) {
        warning("perovskite: Failed to idle the measurement circuit\n");
        hardware_ready = false;
    }
}

static status_t perovskite_measure_step(uint8_t pixel, uint32_t step, int16_t *p_current) {
    const uint32_t step_mv = PEROVSKITE_STEP_MV(step, PVD_PIXEL_FULL_SCALE_MV, sweep.step_count);
    status_t status = pvd_dac_set_pixel_mv(step_mv);
    if (status != SUCCESS) {
        return status;
    }
    os_delay_ms(PEROVSKITE_SETTLE_MS);
    if ((status = ina226_wait_for_fresh_conversion(PEROVSKITE_CONVERSION_TIMEOUT_MS)) != SUCCESS) {
        return status;
    }
    int32_t current_na = 0;
    if ((status = ina226_read_current_na(&current_na)) != SUCCESS) {
        return status;
    }
    *p_current = (int16_t)(current_na / INA226_CURRENT_LSB_NA);
    info("perovskite: px %2u step %2lu set %4lu mV I %8ld nA\n", pixel, (unsigned long)step, (unsigned long)step_mv, (long)current_na);
    // pmb-bus-diag (bench only): the measurement node and follower voltages, to see whether FOLLOW drives PIXEL+
    ina226_measurement_t diag = {0};
    if (ina226_read_measurement(&diag) == SUCCESS) {
        info("perovskite: diag px %2u step %2lu bus %7lu uV follow %7ld uV shunt %8ld nV I %8ld nA\n", pixel,
             (unsigned long)step, (unsigned long)diag.bus_uv, (long)diag.follow_uv, (long)diag.shunt_nv, (long)diag.current_na);
    }
    return SUCCESS;
}

/**
 * Sweeps one pixel upward from 0 V into p_samples, and leaves the circuit idle whether or not it finished. A step that
 * fails is recorded as PEROVSKITE_SAMPLE_INVALID, and the sweep carries on.
 */
static status_t perovskite_sweep_pixel(uint8_t pixel, int16_t *p_samples) {
    uint8_t selected = PMB_PIXEL_NONE;
    status_t status = ERROR_NOT_READY;
    for (uint32_t attempt = 0; attempt < PEROVSKITE_I2C_ATTEMPTS && (status != SUCCESS || selected != pixel); attempt++) {
        selected = PMB_PIXEL_NONE;
        status = adg734_select_pixel(pixel);
        if (status == SUCCESS) {
            status = adg734_read_selected(&selected);
        }
    }
    const bool pixel_routed = status == SUCCESS && selected == pixel;
    if (!pixel_routed) {
        warning("perovskite: Failed to select pixel %u (status=%d, selected=%u)\n", pixel, status, selected);
        sweep.pixel_flags[pixel] |= PEROVSKITE_FLAG_ROUTE_FAILED;
        hardware_ready = false;
    }

    status_t result = SUCCESS;
    uint32_t pixel_failed_steps = 0; // Only the first failed step of a pixel is logged, then a count once it's done
    uint32_t failed_in_a_row = 0;
    for (uint32_t step = sweep.step_count; step < PEROVSKITE_STEP_COUNT; step++) {
        p_samples[step] = PEROVSKITE_SAMPLE_INVALID; // Not measured at this resolution
    }
    for (uint32_t step = 0; step < sweep.step_count; step++) {
        if (perovskite_stop_requested()) {
            result = ERROR_TASK_DISABLED;
            break;
        }
        if (xTaskGetTickCount() - last_checkin_tick >= pdMS_TO_TICKS(PEROVSKITE_CHECKIN_MS)) {
            perovskite_checkin();
        }

        status = ERROR_NOT_READY;
        for (uint32_t attempt = 0; pixel_routed && status != SUCCESS && attempt < PEROVSKITE_I2C_ATTEMPTS; attempt++) {
            status = perovskite_measure_step(pixel, step, &p_samples[step]);
        }
        if (status != SUCCESS) {
            p_samples[step] = PEROVSKITE_SAMPLE_INVALID;
            sweep.failed_steps++;
            if (pixel_routed) {
                if (pixel_failed_steps == 0) {
                    warning("perovskite: px %u step %lu failed (status=%d)\n", pixel, (unsigned long)step, status);
                }
                pixel_failed_steps++;
                hardware_ready = false;
                if (++failed_in_a_row >= PEROVSKITE_MAX_FAILURES_IN_A_ROW && step + 1 < sweep.step_count) {
                    const uint32_t skipped = sweep.step_count - (step + 1);
                    for (uint32_t rest = step + 1; rest < sweep.step_count; rest++) {
                        p_samples[rest] = PEROVSKITE_SAMPLE_INVALID;
                    }
                    sweep.failed_steps += skipped;
                    pixel_failed_steps += skipped;
                    warning("perovskite: px %u: %lu steps failed in a row, skipping the rest\n", pixel,
                            (unsigned long)failed_in_a_row);
                    break;
                }
            }
        } else {
            failed_in_a_row = 0;
        }
    }
    if (pixel_failed_steps > 1) {
        warning("perovskite: px %u had %lu of %lu steps fail\n", pixel, (unsigned long)pixel_failed_steps,
                (unsigned long)sweep.step_count);
    }

    perovskite_idle_circuit();
    return result;
}

/* ---------- PIXEL CHECKS ---------- */

static bool perovskite_sample_valid(int16_t sample) {
    return sample != PEROVSKITE_SAMPLE_INVALID;
}

static int32_t perovskite_abs(int32_t value) {
    return value < 0 ? -value : value;
}

// Whether two pixels' curves agree within PEROVSKITE_DUPLICATE_LSB at every step both measured, and they share at
// least PEROVSKITE_MIN_CHECKED_STEPS of them
static bool perovskite_curves_match(const int16_t *p_a, const int16_t *p_b, uint32_t steps) {
    uint32_t compared = 0;
    for (uint32_t step = 0; step < steps; step++) {
        if (!perovskite_sample_valid(p_a[step]) || !perovskite_sample_valid(p_b[step])) {
            continue;
        }
        if (perovskite_abs((int32_t)p_a[step] - (int32_t)p_b[step]) > PEROVSKITE_DUPLICATE_LSB) {
            return false;
        }
        compared++;
    }
    return compared >= PEROVSKITE_MIN_CHECKED_STEPS;
}

void perovskite_flag_pixels(perovskite_sweep_t *p_sweep) {
    uint32_t steps = p_sweep->step_count;
    if (steps > PEROVSKITE_STEP_COUNT) {
        steps = PEROVSKITE_STEP_COUNT;
    }

    for (uint8_t pixel = 0; pixel < PEROVSKITE_PIXEL_COUNT; pixel++) {
        const int16_t *p_samples = p_sweep->current[pixel];
        uint8_t flags = p_sweep->pixel_flags[pixel] & PEROVSKITE_FLAG_ROUTE_FAILED;
        uint32_t valid = 0;
        bool dead = true;
        int32_t lowest = INT16_MAX;
        int32_t highest = INT16_MIN;

        for (uint32_t step = 0; step < steps; step++) {
            if (!perovskite_sample_valid(p_samples[step])) {
                flags |= PEROVSKITE_FLAG_STEP_FAILED;
                continue;
            }
            const int32_t sample = p_samples[step];
            valid++;
            dead = dead && perovskite_abs(sample) <= PEROVSKITE_DEAD_LSB;
            lowest = sample < lowest ? sample : lowest;
            highest = sample > highest ? sample : highest;
            if (perovskite_abs(sample) >= PEROVSKITE_CLIP_LSB) {
                flags |= PEROVSKITE_FLAG_CLIPPED;
            }
        }

        if (valid > 0 && dead) {
            flags |= PEROVSKITE_FLAG_DEAD;
        } else if (valid >= PEROVSKITE_MIN_CHECKED_STEPS && highest - lowest <= PEROVSKITE_FLAT_LSB) {
            flags |= PEROVSKITE_FLAG_FLAT;
        }
        p_sweep->pixel_flags[pixel] = flags;
    }

    // Constant curves (DEAD or FLAT) match each other anyway and are already flagged, so they aren't compared
    const uint8_t constant = PEROVSKITE_FLAG_DEAD | PEROVSKITE_FLAG_FLAT;
    for (uint8_t a = 0; a < PEROVSKITE_PIXEL_COUNT; a++) {
        for (uint8_t b = a + 1U; b < PEROVSKITE_PIXEL_COUNT; b++) {
            if ((p_sweep->pixel_flags[a] & constant) || (p_sweep->pixel_flags[b] & constant)) {
                continue;
            }
            if (perovskite_curves_match(p_sweep->current[a], p_sweep->current[b], steps)) {
                p_sweep->pixel_flags[a] |= PEROVSKITE_FLAG_DUPLICATE;
                p_sweep->pixel_flags[b] |= PEROVSKITE_FLAG_DUPLICATE;
            }
        }
    }
}

/**
 * Measures a whole sweep and saves it to the slot at next_slot. Only moves on to the next slot if the sweep was saved:
 * a stop or reboot partway leaves MRAM untouched.
 */
static status_t perovskite_run_sweep(void) {
    uint32_t unix_time = 0;

    memset(&sweep, 0, sizeof(sweep));
    sweep.sequence = next_sequence;
    sweep.timestamp = utc_get(&unix_time) == SUCCESS ? unix_time : 0;
    sweep.full_scale_mv = PVD_PIXEL_FULL_SCALE_MV;
    sweep.step_count = step_count; // Fixed for the whole sweep

    for (uint8_t pixel = 0; pixel < PEROVSKITE_PIXEL_COUNT; pixel++) {
        status_t status = perovskite_sweep_pixel(pixel, sweep.current[pixel]);
        if (status != SUCCESS) {
            return status; // Stopped partway. Only complete sweeps are kept
        }
        perovskite_checkin();
    }

    if (sweep.failed_steps == PEROVSKITE_PIXEL_COUNT * sweep.step_count) {
        warning("perovskite: Every step failed, not keeping the sweep\n");
        return ERROR_PROCESSING_FAILED;
    }

    // One line for the whole sweep: each pixel's own flags are in the saved sweep
    perovskite_flag_pixels(&sweep);
    _Static_assert(PEROVSKITE_PIXEL_COUNT <= 16, "a pixel mask must fit in 16 bits");
    uint16_t flagged_pixels = 0;
    uint8_t flags_seen = 0;
    uint32_t flagged_count = 0;
    for (uint8_t pixel = 0; pixel < PEROVSKITE_PIXEL_COUNT; pixel++) {
        if (sweep.pixel_flags[pixel] != 0) {
            flagged_pixels |= (uint16_t)(1U << pixel);
            flags_seen |= sweep.pixel_flags[pixel];
            flagged_count++;
        }
    }
    if (flagged_count > 0) {
        warning("perovskite: %lu of %u pixels flagged (pixels 0x%04x, flags 0x%02x)\n", (unsigned long)flagged_count,
                (unsigned)PEROVSKITE_PIXEL_COUNT, flagged_pixels, flags_seen);
    }
    (void)flagged_pixels; // unused when warning() compiles out
    (void)flags_seen;

    status_t status = perovskite_save_sweep();
    if (status != SUCCESS) {
        return status;
    }
    next_slot = (next_slot + 1U) % PEROVSKITE_SLOT_COUNT;
    next_sequence++;
    return SUCCESS;
}

/**
 * TODO: downlink perovskite data. telemetry.h has no perovskite fields yet, and a sweep (about 2 KB) doesn't fit in the
 * 512-byte downlink packet, so this needs its own packet format split over several packets (read back with
 * perovskite_load_sweep()). Sweeps from before a reboot also need sending, so track which sequence numbers
 * have been sent. Once everything is sent, set perovskite_data_ready_for_downlink back to false, which is what allows
 * the next sweep.
 */
static void perovskite_send_telemetry(const perovskite_sweep_t *p_sweep) {
    (void)p_sweep;
}

// Called only by the perovskite task. Hardware is left alone while the task is disabled.
static status_t perovskite_capture(void) {
    // Without the board a sweep would only measure zeros and overwrite a real sweep in MRAM, so skip it. The hardware
    // is set up again once the board comes back.
    if (device_disabled(PEROVSKITE_ID)) {
        hardware_ready = false;
        return SUCCESS;
    }
    if (!hardware_ready) {
        status_t status = perovskite_init_hardware();
        for (uint32_t attempt = 1; status != SUCCESS && attempt < PEROVSKITE_I2C_ATTEMPTS; attempt++) {
            os_delay_ms(PEROVSKITE_INIT_RETRY_MS);
            status = perovskite_init_hardware();
        }
        if (status != SUCCESS) {
            warning("perovskite: Hardware initialization failed (status=%d)\n", status);
            device_report_failure(PEROVSKITE_ID);
            return status;
        }
        hardware_ready = true;
    }
    if (!slots_scanned) {
        status_t status = perovskite_scan_slots();
        if (status != SUCCESS) {
            return status;
        }
    }
    perovskite_checkin();

    info("perovskite: Starting sweep #%lu\n", (unsigned long)next_sequence);
    status_t status = perovskite_run_sweep();
    if (status != SUCCESS) {
        if (status != ERROR_TASK_DISABLED) {
            warning("perovskite: Sweep not saved (status=%d)\n", status);
        }
        if (status == ERROR_PROCESSING_FAILED) {
            device_report_failure(PEROVSKITE_ID); // Every step failed
        }
        return status;
    }
    info("perovskite: Sweep #%lu done, %u steps failed\n", (unsigned long)sweep.sequence, sweep.failed_steps);

    perovskite_send_telemetry(&sweep);

    perovskite_inputs.new_values.perovskite_data_ready_for_downlink = true;
    command_t cmd_ready = get_state_input_update_command(&perovskite_inputs);
    if (enqueue_command(&cmd_ready) != SUCCESS) {
        warning("perovskite: Failed to enqueue data ready update\n");
    }
    return SUCCESS;
}

// Logs how close the task has come to overflowing its stack. A sweep goes through the deepest calls (MRAM reads and
// writes, logging), so this is checked after each one.
static void perovskite_log_stack_usage(void) {
    const UBaseType_t free_words = uxTaskGetStackHighWaterMark(NULL);
    if (free_words < PEROVSKITE_TASK_STACK_SIZE / 4U) {
        warning("perovskite: stack nearly full: %lu of %u words never used\n", (unsigned long)free_words, PEROVSKITE_TASK_STACK_SIZE);
    } else {
        info("perovskite: stack %lu of %u words never used\n", (unsigned long)free_words, PEROVSKITE_TASK_STACK_SIZE);
    }
}

void exec_command_perovskite(command_t *const p_cmd) {
    if (p_cmd->target != p_perovskite_task) {
        warning("perovskite: Command addressed to another task\n");
        p_cmd->result = ERROR_BAD_TARGET;
        return;
    }

    switch (p_cmd->operation) {
        case OPERATION_PEROVSKITE_SWEEP:
            if (perovskite_stop_requested()) {
                p_cmd->result = ERROR_TASK_DISABLED;
                break;
            }
            if (p_cmd->data_type != CMD_DATA_NONE) {
                p_cmd->result = ERROR_BAD_ARGS;
                break;
            }
            p_cmd->result = perovskite_capture();
            perovskite_log_stack_usage();
            break;
        default:
            warning("perovskite: Unsupported operation %d\n", p_cmd->operation);
            p_cmd->result = ERROR_BAD_ARGS;
            break;
    }
}
