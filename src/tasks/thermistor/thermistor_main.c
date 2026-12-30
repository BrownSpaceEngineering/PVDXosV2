/**
 * thermistor_main.c
 *
 * Main loop of the thermistor task: reads the four NTC thermistors, logs temperatures,
 * and runs the fault-tolerant closed-loop heater control each cycle. See
 * thermistor_driver.h.
 *
 * Created: October 2026
 * Authors: PVDX
 */

#include <math.h>

#include "checks/device_checks.h"
#include "cmd_dispatcher.h"
#include "logging.h"
#include "os_delay.h"
#include "telemetry/telemetry.h"
#include "thermistor_task.h"

// Thermistor task memory structures
thermistor_task_memory_t thermistor_mem;

/**
 * \fn main_thermistor
 *
 * \param pvParameters a void pointer to the parameters required by the thermistor task;
 *      not currently set by config
 *
 * \warning should never return
 */
void main_thermistor(void *pvParameters) {
    info("thermistor: Task Started!\n");

    pvdx_task_t *const current_task = get_current_task();
    command_t cmd_checkin = get_watchdog_checkin_command(current_task);

    status_t status = init_thermistors();
    if (status != SUCCESS) {
        warning("thermistor: init_thermistors() failed (status=%d)\n", status);
    } else {
        info("thermistor: initialized\n");
    }

    const uint32_t interval_ms = 2000;

    while (true) {
        debug("\n---------- Thermistor Task Loop ----------\n");
        device_recheck_if_due(THERMISTOR_ID);

        uint16_t codes[THERM_COUNT];
        float temps[THERM_COUNT];
        status_t rs = therm_read_all(codes, temps);
        if (rs != SUCCESS) {
            warning("thermistor: therm_read_all reported a fault (status=%d)\n", rs);
            // One railed unit is handled by heater_control_update(); every unit railed may mean the thermistors are gone
            uint8_t railed = 0;
            for (uint8_t i = 0; i < THERM_COUNT; i++) {
                if (codes[i] == 0 || (float)codes[i] / THERM_ADC_FS >= THERM_K_OPEN) {
                    railed++;
                }
            }
            if (railed == THERM_COUNT) {
                device_report_failure(THERMISTOR_ID);
            }
        }
        // Temperatures printed as integer milli-degrees to avoid relying on %f in printf.
        for (uint8_t i = 0; i < THERM_COUNT; i++) {
            info("thermistor: T%u = %ld mC\n", i, (long)(temps[i] * 1000.0f));
        }
        // A failed thermistor reads code 0 and 0 C, which would look like a real temperature: send NaN instead
        for (uint8_t i = 0; i < THERM_COUNT; i++) {
            if (codes[i] == 0) {
                temps[i] = NAN;
            }
        }
        // Disabled thermistors "succeed" with a placeholder, which isn't a reading: report them as broken instead
        telemetry_update_thermistor_data(device_disabled(THERMISTOR_ID) ? NULL : temps);

        // Fault-tolerant bang-bang heater control: both heaters together, on the average of the good thermistors.
        heater_control_update(codes);
        info("thermistor: heater1=%s heater2=%s\n", heater_is_on(0) ? "ON" : "OFF", heater_is_on(1) ? "ON" : "OFF");

        // Check in with the watchdog task
        if (should_checkin(current_task)) {
            while (enqueue_command(&cmd_checkin) != SUCCESS) {
                warning("thermistor: Failed to enqueue watchdog checkin command\n");
            }
        }

        os_delay_ms(interval_ms);
    }
}
