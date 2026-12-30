/**
 * display_task.c
 *
 * RTOS task wrapping the driver for a SSD1362 OLED controller within a Midas Displays
 * MDOB256064D1Y-YS display.
 *
 * Created: February 29, 2024
 * Authors: Tanish Makadia, Ignacio Blancas Rodriguez, Aidan Wang, Siddharta Laloux, Zach Mahan
 */

#include "display_task.h"

#include "camera_task.h"
#include "cmd_dispatcher.h"
#include "display_driver.h"
#include "os_delay.h"
#include "semphr.h"
#include "state_machine.h"
#include "telemetry/telemetry.h"

// The state machine inputs the display task sends once a photo is taken: the photo is ready for downlink, and the
// requests that led to it (an uplinked image to show, a TAKE_PHOTO override) are done. Static: the task manager reads it
// after the command is sent
static input_update_data_t display_inputs = {
    .input_update_bitmask = INPUT_UPDATE_BIT(PHOTO_READY_DOWNLINK_UPDATE) | INPUT_UPDATE_BIT(IMAGE_READY_DISPLAY_UPDATE) |
        INPUT_UPDATE_BIT(OVERRIDE_TAKE_PHOTO_UPDATE),
    .new_values = {.photo_taken_for_downlink = true, .image_ready_to_display = false, .override_take_photo = false},
};

/* ---------- SAFE SUSPEND HANDSHAKE (same protocol as the camera task) ---------- */

static volatile bool stop_requested = false;
static StaticSemaphore_t stop_ack_storage;
static SemaphoreHandle_t stop_ack;

bool display_stop_requested(void) {
    return stop_requested;
}

/**
 * \brief Called by the task manager (without the task list mutex) before suspending the display task.
 *
 * \returns true once the display task has blanked the OLED and parked, false on timeout
 */
bool display_prepare_suspend(void) {
    if (stop_ack == NULL) {
        return false;
    }
    // Drain the previous handshake before publishing a new request.
    (void)xSemaphoreTake(stop_ack, 0);
    stop_requested = true;
    return xSemaphoreTake(stop_ack, pdMS_TO_TICKS(3000)) == pdTRUE;
}

/**
 * \brief Called by the task manager before resuming the display task. Nonblocking.
 *
 * \note DISPLAY_RST stays low: the OLED comes back on with an OPERATION_DISPLAY_INIT command,
 *      whose init_display_hardware() pulses RST.
 */
void display_prepare_resume(void) {
    stop_requested = false;
}

/**
 * \brief Called only by main_display. If a stop was requested, blanks the OLED, holds it in reset,
 *      acknowledges the task manager, and waits there until the task is suspended and resumed.
 */
void display_park_if_stopped(void) {
    if (!display_stop_requested()) {
        return;
    }

    // Best effort: this fails harmlessly if the display (or its SPI) was never initialized.
    if (display_off() != SUCCESS) {
        debug("display: display_off failed while parking; holding RST low anyway\n");
    }
    // Holding the SSD1362 in reset blanks the panel whatever state it was in.
    RST_LOW();

    // Admission closed before the stop request, so nothing new can arrive after this reset. No queued display command
    // owns a buffer (uplinked images are saved to MRAM before any command is sent), so dropping them leaks nothing.
    xQueueReset(p_display_task->command_queue);
    xSemaphoreGive(stop_ack);
    // Never self-suspend: the manager could resume us just before a self-suspend.
    while (display_stop_requested()) {
        os_delay_ms(1);
    }
}

/* ---------- PHOTO SEQUENCE ----------
 * display image -> camera capture -> display off -> photo_taken_for_downlink input update
 */

/**
 * \fn request_photo
 *
 * \brief Asks the camera to photograph what is currently on the display
 */
static bool request_photo(void) {
    command_t cmd = get_camera_capture_command();
    const status_t status = enqueue_command(&cmd);
    if (status != SUCCESS) {
        warning("display: Failed to request a photo from the camera (status %d)\n", status);
        return false;
    }
    return true;
}

/**
 * \fn report_photo_taken
 *
 * \brief Tells the state machine that a photo is ready for downlink
 */
static void report_photo_taken(void) {
    command_t cmd = get_state_input_update_command(&display_inputs);
    const status_t status = enqueue_command(&cmd);
    if (status != SUCCESS) {
        warning("display: Failed to report photo taken to the state machine (status %d)\n", status);
    }
}

/**
 * \fn photograph_display
 *
 * \brief The next step of the photo sequence once the image has been drawn (or failed to be): the camera photographs
 *      the display either way, since this sequence is the only time a picture is taken. If the camera can't be asked,
 *      the photo counts as taken, so that STATE_PICTURE_CAPTURE ends now rather than at its timeout and retrying
 *
 * \param draw_result what drawing the image returned
 */
static void photograph_display(status_t draw_result) {
    if (draw_result != SUCCESS) {
        warning("display: couldn't show the image (status %d), photographing anyway\n", draw_result);
    }
    if (!request_photo()) {
        report_photo_taken();
    }
}

/* ---------- DISPATCHABLE FUNCTIONS (sent as commands through the command dispatcher task) ---------- */

/**
 * \fn display_image
 *
 * \brief Overwrites the display buffer with the given buffer and triggers an
 * update of the display
 *
 * \param p_buffer pointer to the image buffer to be displayed
 *
 * \returns `status_t` SUCCESS if the operation was successful, or an error code otherwise
 */
status_t display_image(const color_t *const p_buffer) {
    debug("display: Displaying new image\n");

    display_set_buffer(p_buffer);
    ret_err_status(display_update(), "display: Update failed\n");

    return SUCCESS;
}

/**
 * \fn display_stored_image
 *
 * \brief Shows the image saved with display_store_image(), or the built-in IMAGE_BUFFER_PVDX if no valid one is saved
 *
 * \returns `status_t` SUCCESS if the display was updated, or an error code otherwise
 */
static status_t display_stored_image(void) {
#ifdef NO_MRAM
    info("display: NO_MRAM build, showing the built-in image\n");
    display_set_buffer(IMAGE_BUFFER_PVDX);
#else
    // Loaded straight into the display buffer, so no second 8 KB buffer is needed. A failed load leaves it overwritten,
    // which the built-in image then replaces
    if (mram_record_load(MRAM_REGION_DISPLAY, DISPLAY_STORED_IMAGE_OFFSET, display_buffer, DISPLAY_BUFFER_SIZE)) {
        info("display: Showing the stored image\n");
    } else {
        info("display: No stored image in MRAM, showing the built-in one\n");
        display_set_buffer(IMAGE_BUFFER_PVDX);
    }
#endif
    ret_err_status(display_update(), "display: Update failed");
    return SUCCESS;
}

/**
 * \fn clear_image
 *
 * \brief Clears the display buffer and triggers an update of the display
 *
 * \returns `status_t` SUCCESS if the operation was successful, or an error code otherwise
 */
status_t clear_image(void) {
    debug("display: Clearing currently displayed image\n");

    display_clear_buffer();
    ret_err_status(display_update(), "display: Update failed\n");

    return SUCCESS;
}

/* ---------- NON-DISPATCHABLE FUNCTIONS (do not go through the command dispatcher) ---------- */

_Static_assert(DISPLAY_STORED_IMAGE_OFFSET + DISPLAY_IMAGE_RECORD_SIZE <= MRAM_DISPLAY_SIZE,
               "the stored display image must fit MRAM_REGION_DISPLAY");

/**
 * \fn display_store_image
 *
 * \brief Saves an image to MRAM as the one OPERATION_DISPLAY_STORED_IMAGE shows, surviving reboots. Safe to call from
 * any task (MRAM access is serialized)
 *
 * \param p_buffer DISPLAY_BUFFER_SIZE bytes of image, 2 pixels per byte
 *
 * \returns `status_t` SUCCESS, or ERROR_WRITE_FAILED if any MRAM chip's write failed
 */
status_t display_store_image(const color_t *const p_buffer) {
#ifdef NO_MRAM
    (void)p_buffer;
    warning("display: NO_MRAM build, uplinked image not saved\n");
    return ERROR_WRITE_FAILED;
#endif
    if (!mram_record_save(MRAM_REGION_DISPLAY, DISPLAY_STORED_IMAGE_OFFSET, p_buffer, DISPLAY_BUFFER_SIZE)) {
        warning("display: Failed to save the image to MRAM\n");
        return ERROR_WRITE_FAILED;
    }
    return SUCCESS;
}

/**
 * \fn get_display_image_command
 *
 * \brief Gets the task command for display image
 *
 * \param p_buffer the pointer to the buffer of what we want to display
 *
 * \returns `command_t`, the command to display image
 */
inline command_t get_display_image_command(const color_t *const p_buffer) {
    // NOTE: Be sure to use a pointer to a static lifetime variable to ensure
    // that `*p_data` is still valid when the command is received.
    command_t cmd = {
        .target = p_display_task,
        .operation = OPERATION_DISPLAY_IMAGE,
        .data.display_data = p_buffer,
        .data_type = CMD_DATA_DISPLAY,
        .result = PROCESSING,
    };
    return cmd;
}

/**
 * \fn get_display_stored_image_command
 *
 * \brief Gets the task command to show the image stored in MRAM (or the built-in one)
 *
 * \returns `command_t`, the command to show the stored image
 */
command_t get_display_stored_image_command(void) {
    return (command_t){
        .target = p_display_task,
        .operation = OPERATION_DISPLAY_STORED_IMAGE,
        .data = {0},
        .data_type = CMD_DATA_NONE,
        .result = PROCESSING,
    };
}

/**
 * \fn get_display_init_command
 *
 * \brief Gets the task command to (re)initialise the display hardware
 *
 * \returns `command_t`, the command to initialise the display
 */
command_t get_display_init_command(void) {
    return (command_t){
        .target = p_display_task,
        .operation = OPERATION_DISPLAY_INIT,
        .data = {0},
        .data_type = CMD_DATA_NONE,
        .result = PROCESSING,
    };
}

/**
 * \brief Get a command to put the display to sleep, preserving its image memory.
 */
command_t get_display_off_command(void) {
    return (command_t){
        .target = p_display_task,
        .operation = OPERATION_POWER_OFF,
        .data = {0},
        .data_type = CMD_DATA_NONE,
        .result = PROCESSING,
    };
}

/**
 * \fn exec_command_display
 *
 * \brief Calls the correct function for the command
 *
 * \param p_cmd the pointer to the cmd we want to execute
 *
 */
void exec_command_display(command_t *const p_cmd) {
    if (p_cmd->target != p_display_task) {
        fatal("display: command target is not display! target: %s operation: %d\n", p_cmd->target->name, p_cmd->operation);
    }

    switch (p_cmd->operation) {
        case OPERATION_POWER_OFF:
            p_cmd->result = display_off();
            // The camera turns the display off once it has taken the photo (or given up on it). Reported even if
            // display_off() failed, so STATE_PICTURE_CAPTURE doesn't wait for its timeout: leaving it parks this task,
            // which holds the display in reset
            report_photo_taken();
            break;
        case OPERATION_DISPLAY_INIT:
            p_cmd->result = init_display_hardware();
            // The display has no device check (it is write-only over SPI), so its health comes from setting it up
            telemetry_update_display_data(p_cmd->result == SUCCESS ? TEL_DEVICE_STATUS_OK : TEL_DEVICE_STATUS_BROKEN);
            break;
        case OPERATION_DISPLAY_IMAGE:
            p_cmd->result = display_image((const color_t *)p_cmd->data.display_data);
            photograph_display(p_cmd->result);
            break;
        case OPERATION_DISPLAY_STORED_IMAGE:
            p_cmd->result = display_stored_image();
            photograph_display(p_cmd->result);
            break;
        case OPERATION_CLEAR_IMAGE:
            p_cmd->result = clear_image();
            break;
        default:
            fatal("display: Invalid operation! target: %d operation: %d\n", p_cmd->target, p_cmd->operation);
            break;
    }
    // The display's health in telemetry is this result, so a failure is logged with it
    if (p_cmd->result != SUCCESS) {
        warning("display: operation %d failed (status %d)\n", p_cmd->operation, p_cmd->result);
    }
    telemetry_update_display_result(p_cmd->result);
}

/**
 * \fn init_display
 *
 * \brief Initializes the display task
 *
 * \returns the command queue for the display
 */
QueueHandle_t init_display(void) {
    stop_ack = xSemaphoreCreateBinaryStatic(&stop_ack_storage);
    if (stop_ack == NULL) {
        fatal("display: Failed to create lifecycle acknowledgement semaphore!\n");
    }

    // Initialize the display command queue
    QueueHandle_t display_command_queue_handle = xQueueCreateStatic(
        COMMAND_QUEUE_MAX_COMMANDS, COMMAND_QUEUE_ITEM_SIZE, display_mem.display_command_queue_buffer, &display_mem.display_task_queue);
    if (display_command_queue_handle == NULL) {
        fatal("Failed to create display queue!\n");
    }

    return display_command_queue_handle;
}
