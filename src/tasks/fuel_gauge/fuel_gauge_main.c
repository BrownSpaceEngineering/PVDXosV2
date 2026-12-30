/**
 * fuel_gauge_main.c
 *
 * Main loop of the fuel gauge task: reads all four MAX17205 packs (behind the TCA9546A
 * I2C mux) once per cycle and logs decoded telemetry. See fuel_gauge_driver.h.
 *
 * Created: October 2026
 * Authors: PVDX
 */

#include "checks/device_checks.h"
#include "cmd_dispatcher.h"
#include "fuel_gauge_task.h"
#include "logging.h"
#include "os_delay.h"
#include "tasks/task_manager/state_machine.h"
#include "telemetry/telemetry.h"

// Fuel gauge task memory structures
fuel_gauge_task_memory_t fuel_gauge_mem;

// The state machine input this task owns (static: the task manager reads it after the command is sent)
static input_update_data_t fuel_gauge_inputs = {
    .input_update_bitmask = INPUT_UPDATE_BIT(BATTERY_LEVEL_UPDATE),
};

// The latest mean pack temperature, for fuel_gauge_get_temperature(). Read by other tasks, so it only changes in
// critical sections.
static float latest_temp_c = 0.0f;
static TickType_t latest_temp_tick = 0;
static bool have_temp = false;

bool fuel_gauge_get_temperature(float *const p_temp_c) {
    taskENTER_CRITICAL();
    const bool fresh = have_temp && (xTaskGetTickCount() - latest_temp_tick) <= pdMS_TO_TICKS(FUEL_GAUGE_TEMP_MAX_AGE_MS);
    const float temp_c = latest_temp_c;
    taskEXIT_CRITICAL();

    if (fresh) {
        *p_temp_c = temp_c;
    }
    return fresh;
}

// Checks in with the watchdog if it's time. Called between the task's slow steps, not just once a loop: with the sensors
// bus held every transfer times out, and init, a read of all packs and the EPS check that follows a failure together ran
// past the 10 s watchdog timeout (2026-12-22 bench, a gauge holding the bus at boot: "FuelGauge task has not checked in")
static void fuel_gauge_checkin(pvdx_task_t *const task, command_t *const cmd_checkin) {
    if (should_checkin(task)) {
        while (enqueue_command(cmd_checkin) != SUCCESS) {
            warning("fuel_gauge: Failed to enqueue watchdog checkin command\n");
        }
    }
}

/**
 * \fn main_fuel_gauge
 *
 * \param pvParameters a void pointer to the parameters required by the fuel gauge task;
 *      not currently set by config
 *
 * \warning should never return
 */
void main_fuel_gauge(void *pvParameters) {
    info("fuel_gauge: Task Started!\n");

    pvdx_task_t *const current_task = get_current_task();
    command_t cmd_checkin = get_watchdog_checkin_command(current_task);

    status_t status = init_fuel_gauges();
    if (status != SUCCESS) {
        warning("fuel_gauge: init_fuel_gauges() failed (status=%d)\n", status);
    } else {
        debug("fuel_gauge: initialized\n");
    }
    fuel_gauge_checkin(current_task, &cmd_checkin);

    // Kept below the watchdog timeout/2 so the task still checks in on time.
    const uint32_t read_interval_ms = 2000;

    while (true) {
        debug("\n---------- Fuel Gauge Task Loop ----------\n");
        device_recheck_if_due(EPS_ID);
        fuel_gauge_checkin(current_task, &cmd_checkin);

        fg_reading_t packs[FG_NUM_PACKS];
        (void)fg_read_all(packs); // warns when a pack starts failing, and logs when it reads again
        fuel_gauge_checkin(current_task, &cmd_checkin);
        // With EPS_ID disabled (its check failed) fg_read_all() fills in placeholders marked valid (a full pack), which
        // must not count as a reading: the charge is unknown, so the battery level below is empty until a check passes
        const bool gauges_disabled = device_disabled(EPS_ID);
        // Floats printed as integer milli-units to avoid relying on %f in printf.
        // The battery level for the state machine is the lowest state of charge among the packs that read
        bool any_valid = false;
        float min_soc_pct = 0.0f;
        float temp_sum_c = 0.0f;
        uint8_t temp_count = 0;
        for (uint8_t ch = 0; ch < FG_NUM_PACKS; ch++) {
            fg_reading_t *p = &packs[ch];
            if (!p->valid || gauges_disabled) {
                continue; // fg_read_all() has logged it (or EPS_ID's check did)
            }
            telemetry_update_eps_data(ch, p->soc_pct, p->pack_voltage, p->current_a, p->temp_c);
            debug("fuel_gauge: pack %u SOC=%ld m%%  Vpack=%ld mV  I=%ld mA  T=%ld mC\n", ch, (long)(p->soc_pct * 1000.0f),
                  (long)(p->pack_voltage * 1000.0f), (long)(p->current_a * 1000.0f), (long)(p->temp_c * 1000.0f));
            if (!any_valid || p->soc_pct < min_soc_pct) {
                min_soc_pct = p->soc_pct;
            }
            any_valid = true;
            if (p->temp_c >= FUEL_GAUGE_TEMP_MIN_C && p->temp_c <= FUEL_GAUGE_TEMP_MAX_C) {
                temp_sum_c += p->temp_c;
                temp_count++;
            }
        }
        if (temp_count > 0) {
            taskENTER_CRITICAL();
            latest_temp_c = temp_sum_c / (float)temp_count;
            latest_temp_tick = xTaskGetTickCount();
            have_temp = true;
            taskEXIT_CRITICAL();
        }

        // Report the battery level as a 0..1 fraction (the scale states.c uses). If no pack read, the charge is unknown,
        // so report an empty battery: the satellite stays in low power until a gauge reads again (the EPS check is
        // retried, see device_recheck_if_due()) or the ground overrides it (FORCE_HIGH)
        static bool none_read = false; // Warned about this outage already (once, not every cycle)
        float level = 0.0f;
        if (any_valid) {
            level = min_soc_pct / 100.0f;
            level = (level < 0.0f) ? 0.0f : (level > 1.0f) ? 1.0f : level;
            if (none_read) {
                info("fuel_gauge: a pack reads again, battery level from the gauges\n");
                none_read = false;
            }
        } else {
            if (!none_read) {
                warning("fuel_gauge: no pack read, reporting an empty battery (low power until a gauge reads or the ground "
                        "overrides)\n");
                none_read = true;
            }
            // Every gauge failed: the check (which passes while any gauge works) decides whether they're gone
            device_report_failure(EPS_ID);
            fuel_gauge_checkin(current_task, &cmd_checkin);
        }
        fuel_gauge_inputs.new_values.battery_level = level;
        command_t cmd_battery = get_state_input_update_command(&fuel_gauge_inputs);
        if (enqueue_command(&cmd_battery) != SUCCESS) {
            warning("fuel_gauge: Failed to enqueue battery level update\n");
        }
        debug("fuel_gauge: battery level %ld/1000\n", (long)(level * 1000.0f));

        if (fg_alrt_asserted()) {
            warning("fuel_gauge: ALRT asserted - scanning\n");
            fg_scan_alerts();
        }

        fuel_gauge_checkin(current_task, &cmd_checkin);

        os_delay_ms(read_interval_ms);
    }
}
