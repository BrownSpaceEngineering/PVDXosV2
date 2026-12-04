#ifndef REFLASH_H
#define REFLASH_H

#include "globals.h"

#define REFLASH_TASK_STACK_SIZE 1024

typedef struct {
    StackType_t overflow_buffer[TASK_STACK_OVERFLOW_PADDING];
    StackType_t reflash_task_stack[REFLASH_TASK_STACK_SIZE];
    uint8_t command_queue_buffer[COMMAND_QUEUE_MAX_COMMANDS * COMMAND_QUEUE_ITEM_SIZE];
    StaticQueue_t command_queue;
    StaticTask_t reflash_task_tcb;
} reflash_task_memory_t;

extern reflash_task_memory_t reflash_mem;

QueueHandle_t init_reflash(void);
command_t get_reflash_check_command(void);
void exec_command_reflash(command_t *command);
// Called only by the reflash worker; scans are serialized in that task.
status_t reflash_bootloaders(void);
void reflash_report_completion(void);
void reflash_checkin(void);

void main_reflash_task(void *pvParameters);

#endif
