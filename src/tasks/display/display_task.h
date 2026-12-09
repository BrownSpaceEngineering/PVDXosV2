#ifndef DISPLAY_TASK_H
#define DISPLAY_TASK_H

// Includes
#include "drivers/display/display_driver.h"
#include "drivers/mram/mram_map.h"
#include "globals.h"
#include "image_buffer_BrownLogo.h"
#include "image_buffer_PVDX.h"
#include "logging.h"
#include "watchdog_task.h"

// The image OPERATION_DISPLAY_STORED_IMAGE shows, kept in MRAM_REGION_DISPLAY as a record of DISPLAY_BUFFER_SIZE bytes
#define DISPLAY_IMAGE_RECORD_SIZE (MRAM_RECORD_OVERHEAD + DISPLAY_BUFFER_SIZE)
#define DISPLAY_STORED_IMAGE_OFFSET 0u

// FreeRTOS Task structs
// Memory for the display task
#define DISPLAY_TASK_STACK_SIZE 1024 // Size of the stack in words (multiply by 4 to get bytes)

// Placed in a struct to ensure that the TCB is placed higher than the stack in memory
//^ This ensures that stack overflows do not corrupt the TCB (since the stack grows downwards)
typedef struct {
    StackType_t overflow_buffer[TASK_STACK_OVERFLOW_PADDING];
    StackType_t display_task_stack[DISPLAY_TASK_STACK_SIZE];
    uint8_t display_command_queue_buffer[COMMAND_QUEUE_MAX_COMMANDS * COMMAND_QUEUE_ITEM_SIZE];
    StaticQueue_t display_task_queue;
    StaticTask_t display_task_tcb;
} display_task_memory_t;

extern display_task_memory_t display_mem;

void main_display(void *pvParameters);
status_t display_image(const color_t *const p_buffer);
status_t clear_image(void);
QueueHandle_t init_display(void);
status_t display_update(void);
void display_set_buffer(const color_t *const p_buffer);
void display_clear_buffer(void);
status_t display_store_image(const color_t *const p_buffer);
command_t get_display_image_command(const color_t *const p_buffer);
command_t get_display_stored_image_command(void);
command_t get_display_init_command(void);
command_t get_display_off_command(void);
void exec_command_display(command_t *const p_cmd);
bool display_stop_requested(void);
bool display_prepare_suspend(void);
void display_prepare_resume(void);
void display_park_if_stopped(void);

#endif // DISPLAY_TASK_H
