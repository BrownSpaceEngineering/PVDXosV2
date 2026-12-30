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

    // Kept below the watchdog timeout/2 so the task still checks in on time.
    const uint32_t read_interval_ms = 2000;

    while (true) {
        debug("\n---------- Fuel Gauge Task Loop ----------\n");
        device_recheck_if_due(EPS_ID);

        fg_reading_t packs[FG_NUM_PACKS];
        status_t rs = fg_read_all(packs);
        if (rs != SUCCESS) {
            warning("fuel_gauge: fg_read_all failed for at least one pack (status=%d)\n", rs);
        }
        // Floats printed as integer milli-units to avoid relying on %f in printf.
        // The battery level for the state machine is the lowest state of charge among the packs that read
        bool any_valid = false;
        float min_soc_pct = 0.0f;
        float temp_sum_c = 0.0f;
        uint8_t temp_count = 0;
        for (uint8_t ch = 0; ch < FG_NUM_PACKS; ch++) {
            fg_reading_t *p = &packs[ch];
            if (!p->valid) {
                warning("fuel_gauge: pack %u no data\n", ch);
                telemetry_update_sensor_status(TEL_SENSOR_BATTERY_1 + ch, TEL_DEVICE_STATUS_BROKEN);
                continue;
            }
            // Disabled gauges read as valid placeholders, which aren't battery data: report the pack as broken instead
            if (device_disabled(EPS_ID)) {
                telemetry_update_sensor_status(TEL_SENSOR_BATTERY_1 + ch, TEL_DEVICE_STATUS_BROKEN);
            } else {
                telemetry_update_eps_data(ch, p->soc_pct, p->pack_voltage, p->current_a, p->temp_c);
            }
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

        // Report the battery level as a 0..1 fraction (the scale states.c uses). If no pack read, report full power
        // so that a dead fuel gauge never forces the satellite into low power.
        float level = 1.0f;
        if (any_valid) {
            level = min_soc_pct / 100.0f;
            level = (level < 0.0f) ? 0.0f : (level > 1.0f) ? 1.0f : level;
        } else {
            warning("fuel_gauge: no pack read, reporting full battery\n");
            // Every gauge failed: the check (which passes while any gauge works) decides whether they're gone
            device_report_failure(EPS_ID);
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

        // Check in with the watchdog task
        if (should_checkin(current_task)) {
            while (enqueue_command(&cmd_checkin) != SUCCESS) {
                warning("fuel_gauge: Failed to enqueue watchdog checkin command\n");
            }
        }

        os_delay_ms(read_interval_ms);
    }
}
