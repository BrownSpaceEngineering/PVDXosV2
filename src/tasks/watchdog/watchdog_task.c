/**
 * watchdog_task.c
 *
 * RTOS task wrapping the driver for an Atmel SAMD51's hardware watchdog timer. This task is
 * responsible for monitoring the check-ins of other tasks and resetting the system if a
 * task fails to check in within the allowed time.
 *
 * Created: January 28, 2024
 * Authors: Oren Kohavi, Tanish Makadia, Siddharta Laloux, Zach Mahan
 */

#include "watchdog_task.h"

/* ---------- DISPATCHABLE FUNCTIONS (sent as commands through the command dispatcher task) ---------- */

/**
 * \fn watchdog_checkin
 *
 * \brief Updates the last checkin time of the given task to prove that it is
 *        still running
 *
 * \param p_task a constant task pointer; the task to check-in
 *
 * \warning Acquires the task list mutex
 * \warning Modifies the given task struct
 */
void watchdog_checkin(pvdx_task_t *const p_task) {
    if (!p_task) {
        fatal("Attempted to update checkin time of null task!\n");
    }

    if (!(p_task->has_registered)) {
        // A task that was just disabled can still have a checkin waiting in the queue, so this is not an error
        debug("watchdog: ignoring checkin from unregistered %s task\n", p_task->name);
        return;
    }

    lock_mutex(task_list_mutex);

    // update the last checkin time
    p_task->last_checkin_time_ticks = xTaskGetTickCount();

    unlock_mutex(task_list_mutex);
    debug("watchdog: %s task checked in\n", p_task->name);
}

/* ---------- NON-DISPATCHABLE FUNCTIONS (do not go through the command dispatcher) ---------- */

/**
 * \fn init_watchdog
 *
 * \brief Initialises the watchdog command queue. The hardware watchdog (period and early warning interrupt) is
 *        configured by the bootloader's watchdog_setup() before PVDXos starts.
 *
 * \returns QueueHandle_t, a handle to the created queue
 *
 * \see `init_task_pointer()` for usage of functions of the type `init_<TASK>()`
 */
QueueHandle_t init_watchdog(void) {
    // Create watchdog command queue
    watchdog_command_queue_handle = xQueueCreateStatic(COMMAND_QUEUE_MAX_COMMANDS, COMMAND_QUEUE_ITEM_SIZE,
                                                       watchdog_mem.watchdog_command_queue_buffer, &watchdog_mem.watchdog_task_queue);

    if (watchdog_command_queue_handle == NULL) {
        fatal("Failed to create watchdog queue!\n");
    }

    // Initialize the 'last_checkin_time_ticks' field of each task
    // Iterate using the 'name' field rather than the handle field, since not all tasks will have a handle at this point
    for (size_t i = 0; task_list[i] != NULL; i++) {
        task_list[i]->last_checkin_time_ticks =
            0; // 0 Is a special value that indicates that the task has not checked in yet (or is not running)
    }

    for (size_t i = 0; task_list[i] != NULL; i++) {
        task_list[i]->has_registered = false;
    }

    return watchdog_command_queue_handle;
}

/**
 * \fn pet_watchdog
 *
 * \brief Writes the correct key in the hardware watchdog's clear register,
 *        delaying the next timeout
 */
void pet_watchdog(void) {
    debug("hardware-watchdog: Petted\n");
    watchdog_pet();
}

/**
 * \fn kick_watchdog
 *
 * \brief Writes the incorrect key in the hardware watchdog's clear register,
 *        triggering a system-reboot.
 *
 * \warning Satellite will restart execution from the bootloader
 */
void kick_watchdog(void) {
    debug("hardware-watchdog: Kicked\n");
    watchdog_kick();
}

/**
 * \fn ensure_watchdog_enabled
 *
 * \brief Turns the hardware watchdog on if the bootloader didn't. Stage 2 always enables it, but when every stage-2
 *      copy fails its CRC, stage 1 starts the OS directly and the watchdog is still off from reset.
 *
 * \returns true if the watchdog was off and has been turned on here
 */
bool ensure_watchdog_enabled(void) {
    if (hri_wdt_get_CTRLA_ENABLE_bit(WDT) || hri_wdt_get_CTRLA_ALWAYSON_bit(WDT)) {
        return false;
    }
    // When ASF's WDT_0_init() finds the watchdog off, it sets the period to CONF_WDT_PER (8 cycles, about 8 ms), so set
    // the same 16 s period as stage 2's watchdog_setup() before turning it on. The early-warning interrupt stays off:
    // PVDXos's WDT_Handler doesn't clear it.
    watchdog_set_period(WDT_CONFIG_PER_CYC16384);
    watchdog_enable();
    watchdog_pet();
    return true;
}

/**
 * \fn get_watchdog_checkin_command
 *
 * \brief Given a pointer to a `pvdx_task_t` struct, returns a command to
 *      check-in with the watchdog task.
 *
 * \param p_task a pointer to the task
 *
 * \return a command, the watchdog checkin command
 */
inline command_t get_watchdog_checkin_command(pvdx_task_t *const p_task) {
    // NOTE: Be sure to use the address of the task handle within the global task list (static lifetime) to ensure
    // that `*p_data` is still valid when the command is received.
    return (command_t){
        .target = p_watchdog_task,
        .operation = OPERATION_CHECKIN,
        .data.pvdx_task = p_task,
        .data_type = CMD_DATA_PVDX_TASK,
        .result = NO_STATUS_RETURN,
    };
}

/**
 * \fn register_task_with_watchdog
 *
 * \brief Registers a task with the watchdog so that checkins are monitored.
 *
 * \param p_task a pointer to the task to be registered
 *
 * \return void
 *
 * \warning This function is not thread-safe and should only be called from
 *      within a critical section, with the task list mutex acquired
 * \warning modifies the task list
 */
void register_task_with_watchdog(pvdx_task_t *const p_task) {
    // TODO: check if we can assert task_list_mutex acquired in current task
    if (p_task == NULL) {
        fatal("Tried to register a NULL task handle with watchdog\n");
    }

    if (p_task->has_registered) {
        fatal("%s task tried to register a second time with watchdog\n", p_task->name);
    }

    // initialize running times and require the task to check in
    p_task->last_checkin_time_ticks = xTaskGetTickCount();
    p_task->has_registered = true;
    debug("%s task registered with watchdog\n", p_task->name);
}

/**
 * \fn unregister_task_with_watchdog
 *
 * \brief unregisters a task with the watchdog so that checkins are not longer
 *        monitored.
 *
 * \param p_task a pointer to the task to be unregistered
 *
 * \return void
 *
 * \warning This function is not thread-safe and should only be called from
 *      within a critical section, with the task list mutex acquired
 * \warning modifies the task list
 */
void unregister_task_with_watchdog(pvdx_task_t *const p_task) {
    if (!p_task) {
        fatal("Attempted to update checkin time of null task!\n");
    }

    if (!(p_task->has_registered)) {
        fatal("%s task tried to unregister a second time with watchdog\n", p_task->name);
    }

    p_task->last_checkin_time_ticks = 0xDEADBEEF; // 0xDEADBEEF is a special value that indicates that the task is not running
    p_task->has_registered = false;
    debug("%s task unregistered with watchdog\n", p_task->name);
}

/**
 * \fn exec_command_task_manager
 *
 * \brief Executes a command received by the watchdog task
 *
 * \param p_cmd a pointer to a command forwarded to the task manager
 *
 * \return void
 *
 * \warning fatal error if target wrong or operation undefined
 */
void exec_command_watchdog(command_t *const p_cmd) {
    if (p_cmd->target != p_watchdog_task) {
        fatal("watchdog: command target is not watchdog! target: %d operation: %d\n", p_cmd->target->name, p_cmd->operation);
    }

    switch (p_cmd->operation) {
        case OPERATION_CHECKIN:
            watchdog_checkin(p_cmd->data.pvdx_task);
            break;
        default:
            fatal("watchdog: Invalid operation! target: %d operation: %d\n", p_cmd->target, p_cmd->operation);
            break;
    }
}
