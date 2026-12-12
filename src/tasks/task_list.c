/**
 * task_list.c
 *
 * Global list of all tasks running on PVDXos. This list is used to initialize all tasks in the system
 * and to provide access to global task data through `pvdx_task_t*` pointers.
 *
 * Created: January 24, 2025
 * Authors: Oren Kohavi, Tanish Makadia, Yi Lyo, Siddharta Laloux
 */

#include "task_list.h"

#include "camera_task.h"
#include "display_task.h"
#include "globals.h"
#include "heartbeat_task.h"
#include "task_manager_task.h"
#include "tasks/adcs/adcs_task.h"
#include "tasks/cfdp/cfdp_task.h"
#include "tasks/fuel_gauge/fuel_gauge_task.h"
#include "tasks/perovskite/perovskite_task.h"
#include "tasks/reflash/reflash_task.h"
#include "tasks/thermistor/thermistor_task.h"
#include "uhf_radio/uhf_radio_task.h"

// An ADCS_POLARITY_TEST build runs only what the polarity test needs (see task_list[] below). Tasks left out of
// task_list[] are never created; these flags keep them disabled too, so a command sent to one is refused rather than
// queued on a queue that doesn't exist.
#ifdef ADCS_POLARITY_TEST
    #define ENABLED_OUTSIDE_POLARITY_TEST false
#else
    #define ENABLED_OUTSIDE_POLARITY_TEST true
#endif

// Define task structs; tasks are mutable so not constant
pvdx_task_t watchdog_task = {.name = "Watchdog",
                             .enabled = true,
                             .handle = NULL,
                             .command_queue = NULL,
                             .init = init_watchdog,
                             .function = main_watchdog,
                             .stack_size = WATCHDOG_TASK_STACK_SIZE,
                             .stack_buffer = watchdog_mem.watchdog_task_stack,
                             .pvParameters = NULL,
                             .priority = 4, // Above everything, so it can always check in and feed the hardware watchdog
                             .task_tcb = &watchdog_mem.watchdog_task_tcb,
                             .watchdog_timeout_ms = 10000,
                             .last_checkin_time_ticks = 0xDEADBEEF,
                             .has_registered = false,
                             .task_type = OS};

pvdx_task_t task_manager_task = {.name = "TaskManager",
                                 .enabled = true,
                                 .handle = NULL,
                                 .command_queue = NULL,
                                 .init = init_task_manager,
                                 .function = main_task_manager,
                                 .stack_size = TASK_MANAGER_TASK_STACK_SIZE,
                                 .stack_buffer = task_manager_mem.task_manager_task_stack,
                                 .pvParameters = NULL,
                                 // Above the subtasks (2): they cannot run until it has created them all and the
                                 // state machine has suspended the ones the first state does not list
                                 .priority = 3,
                                 .task_tcb = &task_manager_mem.task_manager_task_tcb,
                                 .watchdog_timeout_ms = 10000,
                                 .last_checkin_time_ticks = 0xDEADBEEF,
                                 .has_registered = false,
                                 .task_type = OS};

pvdx_task_t adcs_task = {.name = "ADCS",
                         .enabled = true,
                         .handle = NULL,
                         .command_queue = NULL,
                         .init = init_adcs,
                         .function = main_adcs,
                         .stack_size = ADCS_TASK_STACK_SIZE,
                         .stack_buffer = adcs_mem.adcs_task_stack,
                         .pvParameters = NULL,
                         .priority = 2,
                         .task_tcb = &adcs_mem.adcs_task_tcb,
                         .watchdog_timeout_ms = 5000,
                         .last_checkin_time_ticks = 0xDEADBEEF,
                         .has_registered = false,
                         .task_type = SENSOR};

pvdx_task_t display_task = {.name = "Display",
                            .enabled = ENABLED_OUTSIDE_POLARITY_TEST,
                            .handle = NULL,
                            .command_queue = NULL,
                            .init = init_display,
                            .function = main_display,
                            .stack_size = DISPLAY_TASK_STACK_SIZE,
                            .stack_buffer = display_mem.display_task_stack,
                            .pvParameters = NULL,
                            .priority = 2,
                            .task_tcb = &display_mem.display_task_tcb,
                            .watchdog_timeout_ms = 10000,
                            .last_checkin_time_ticks = 0xDEADBEEF,
                            .has_registered = false,
                            .task_type = ACTUATOR};

pvdx_task_t heartbeat_task = {
    .name = "Heartbeat",
    .enabled = ENABLED_OUTSIDE_POLARITY_TEST,
    .handle = NULL,
    .command_queue = NULL,
    .init = NULL,
    .function = main_heartbeat,
    .stack_size = HEARTBEAT_TASK_STACK_SIZE,
    .stack_buffer = heartbeat_mem.heartbeat_task_stack,
    .pvParameters = NULL,
    .priority = 2,
    .task_tcb = &heartbeat_mem.heartbeat_task_tcb,
    .watchdog_timeout_ms = 10000,
    .last_checkin_time_ticks = 0xDEADBEEF,
    .has_registered = false,
    .task_type = ACTUATOR // not OS, so that the state machine can turn it on and off (see STATE_FAKE_HEARTBEAT)
};

pvdx_task_t cfdp_task = {.name = "CFDP",
                         .enabled = false,
                         .handle = NULL,
                         .command_queue = NULL,
                         .init = init_cfdp,
                         .function = main_cfdp,
                         .stack_size = CFDP_TASK_STACK_SIZE,
                         .stack_buffer = cfdp_mem.cfdp_task_stack,
                         .pvParameters = NULL,
                         .priority = 2,
                         .task_tcb = &cfdp_mem.cfdp_task_tcb,
                         .watchdog_timeout_ms = 10000,
                         .last_checkin_time_ticks = 0xDEADBEEF,
                         .has_registered = false,
                         .task_type = ACTUATOR};

pvdx_task_t uhf_radio_task = {.name = "Radio",
                              .enabled = ENABLED_OUTSIDE_POLARITY_TEST,
                              .handle = NULL,
                              .command_queue = NULL,
                              .init = init_uhf_radio,
                              .function = main_uhf_radio,
                              .stack_size = UHF_RADIO_TASK_STACK_SIZE,
                              .stack_buffer = uhf_radio_mem.uhf_radio_task_stack,
                              .pvParameters = NULL,
                              .priority = 2,
                              .task_tcb = &uhf_radio_mem.uhf_radio_task_tcb,
                              .watchdog_timeout_ms = 10000,
                              .last_checkin_time_ticks = 0xDEADBEEF,
                              .has_registered = false,
                              .task_type = ACTUATOR};

pvdx_task_t fuel_gauge_task = {.name = "FuelGauge",
                               .enabled = true,
                               .handle = NULL,
                               .command_queue = NULL,
                               .init = NULL,
                               .function = main_fuel_gauge,
                               .stack_size = FUEL_GAUGE_TASK_STACK_SIZE,
                               .stack_buffer = fuel_gauge_mem.fuel_gauge_task_stack,
                               .pvParameters = NULL,
                               .priority = 2,
                               .task_tcb = &fuel_gauge_mem.fuel_gauge_task_tcb,
                               .watchdog_timeout_ms = 10000,
                               .last_checkin_time_ticks = 0xDEADBEEF,
                               .has_registered = false,
                               .task_type = SENSOR};

pvdx_task_t thermistor_task = {.name = "Thermistor",
                               // Disabled until a state lists it: otherwise it can run briefly at startup, switch a
                               // heater on, and then be suspended by the state machine with the heater left on
                               .enabled = false,
                               .handle = NULL,
                               .command_queue = NULL,
                               .init = NULL,
                               .function = main_thermistor,
                               .stack_size = THERMISTOR_TASK_STACK_SIZE,
                               .stack_buffer = thermistor_mem.thermistor_task_stack,
                               .pvParameters = NULL,
                               .priority = 2,
                               .task_tcb = &thermistor_mem.thermistor_task_tcb,
                               .watchdog_timeout_ms = 10000,
                               .last_checkin_time_ticks = 0xDEADBEEF,
                               .has_registered = false,
                               .task_type = SENSOR};

pvdx_task_t camera_task = {.name = "Camera",
                           .enabled = false,
                           .handle = NULL,
                           .command_queue = NULL,
                           .init = init_camera,
                           .prepare_suspend = camera_prepare_suspend,
                           .prepare_resume = camera_prepare_resume,
                           .function = main_camera,
                           .stack_size = CAMERA_TASK_STACK_SIZE,
                           .stack_buffer = camera_mem.camera_task_stack,
                           .pvParameters = NULL,
                           .priority = 2,
                           .task_tcb = &camera_mem.camera_task_tcb,
                           .watchdog_timeout_ms = 10000,
                           .last_checkin_time_ticks = 0xDEADBEEF,
                           .has_registered = false,
                           .task_type = SENSOR};

pvdx_task_t perovskite_task = {.name = "Perovskite",
                               .enabled = false,
                               .handle = NULL,
                               .command_queue = NULL,
                               .init = init_perovskite,
                               .prepare_suspend = perovskite_prepare_suspend,
                               .prepare_resume = perovskite_prepare_resume,
                               .function = main_perovskite,
                               .stack_size = PEROVSKITE_TASK_STACK_SIZE,
                               .stack_buffer = perovskite_mem.perovskite_task_stack,
                               .pvParameters = NULL,
                               .priority = 2,
                               .task_tcb = &perovskite_mem.perovskite_task_tcb,
                               .watchdog_timeout_ms = 10000,
                               .last_checkin_time_ticks = 0xDEADBEEF,
                               .has_registered = false,
                               .task_type = SENSOR};

pvdx_task_t reflash_task = {.name = "Reflash",
                            .enabled = false,
                            .handle = NULL,
                            .command_queue = NULL,
                            .init = init_reflash,
                            .function = main_reflash_task,
                            .stack_size = REFLASH_TASK_STACK_SIZE,
                            .stack_buffer = reflash_mem.reflash_task_stack,
                            .pvParameters = NULL,
                            .priority = 1,
                            .task_tcb = &reflash_mem.reflash_task_tcb,
                            .watchdog_timeout_ms = 10000,
                            .last_checkin_time_ticks = 0xDEADBEEF,
                            .has_registered = false,
                            .task_type = ACTUATOR}; // enabled only for state-machine-requested scans

// and define their constant pointers
pvdx_task_t *const p_watchdog_task = &watchdog_task;
pvdx_task_t *const p_task_manager_task = &task_manager_task;
pvdx_task_t *const p_adcs_task = &adcs_task;
pvdx_task_t *const p_display_task = &display_task;
pvdx_task_t *const p_heartbeat_task = &heartbeat_task;
pvdx_task_t *const p_cfdp_task = &cfdp_task;
pvdx_task_t *const p_uhf_radio_task = &uhf_radio_task;
pvdx_task_t *const p_fuel_gauge_task = &fuel_gauge_task;
pvdx_task_t *const p_thermistor_task = &thermistor_task;
pvdx_task_t *const p_camera_task = &camera_task;
pvdx_task_t *const p_perovskite_task = &perovskite_task;
pvdx_task_t *const p_reflash_task = &reflash_task;
pvdx_task_t *const task_list_null_terminator = NULL;

// Global list of all tasks running on PVDXos (see `pvdx_task_t` definition in globals.h)
// ***********************************************************************
// ***  DO NOT CHANGE THE ORDER OF THE FIRST THREE OS-INTEGRITY TASKS  ***
// ***********************************************************************
// NOTE: Watchdog task must be first in the list, Command Dispatcher second, and Task Manager third.
// If you change the order of any of these, make sure that main.c reflects the change and update this comment.
#ifdef ADCS_POLARITY_TEST
// Only the polarity test (ADCS) and what it relies on: the fuel gauge supplies the battery level that puts the
// satellite in low power idle, where the test holds the coils off. No radio, no CFDP, nothing else is even created.
pvdx_task_t *task_list[] = {
    p_watchdog_task, p_task_manager_task, p_adcs_task, p_fuel_gauge_task, task_list_null_terminator,
};
#else
pvdx_task_t *task_list[] = {
    p_watchdog_task,  p_task_manager_task, p_adcs_task,       p_display_task, p_heartbeat_task,  p_cfdp_task,
    p_uhf_radio_task, p_fuel_gauge_task,   p_thermistor_task, p_camera_task,  p_perovskite_task, p_reflash_task,
    task_list_null_terminator,
};
#endif

/**
 * \fn get_current_task
 *
 * \brief Returns a pointer to the `pvdx_task_t` struct associated with the calling task
 *
 * \return `pvdx_task_t*`
 */
inline pvdx_task_t *get_current_task(void) {
    // handle = NULL means current task
    return (pvdx_task_t *)pvTaskGetThreadLocalStoragePointer(NULL, 0);
}

/**
 * \fn get_command_queue_block_time_ticks
 *
 * \brief Given a pointer to a `pvdx_task_t` struct, returns the maximum block time in ticks when attempting to dequeue
 *        a command from the task's command queue.
 *
 * \param p_task Pointer to the `pvdx_task_t` of the task whose block time is desired
 *
 * \return `TickType_t`
 *
 */
inline TickType_t get_command_queue_block_time_ticks(pvdx_task_t *const p_task) {
    return pdMS_TO_TICKS(p_task->watchdog_timeout_ms / 2);
}

/**
 * \fn should_checkin
 *
 * \brief Returns `true` if the given task is registered with the watchdog
 *        (i.e. whether its checkins are being tracked)
 *
 * \return `bool`
 */
inline bool should_checkin(pvdx_task_t *const p_task) {
    return p_task->enabled;
}
