/** Command-driven bootloader integrity scan and repair task. */
#include "logging.h"
#include "reflash_task.h"
#include "task_list.h"

reflash_task_memory_t reflash_mem;

void main_reflash_task(void *pvParameters) {
    (void)pvParameters;
    info("reflash: Task started\n");

    pvdx_task_t *const current_task = get_current_task();
    const TickType_t queue_block_time_ticks = get_command_queue_block_time_ticks(current_task);
    command_t command;

    while (true) {
        // Process one command at a time so watchdog check-ins are not starved.
        if (xQueueReceive(current_task->command_queue, &command, queue_block_time_ticks) == pdPASS) {
            exec_command_reflash(&command);
        }
        reflash_checkin();
    }
}
