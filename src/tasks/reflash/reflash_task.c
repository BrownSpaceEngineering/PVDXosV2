#include "reflash_task.h"

#include <string.h>

#include "cmd_dispatcher.h"
#include "flash_driver.h"
#include "logging.h"
#include "mram_map.h"
#include "state_machine.h"
#include "task_list.h"
#include "watchdog_task.h"

// Static lifetime: the task manager reads this after the command is queued.
static input_update_data_t reflash_inputs = {
    .input_update_bitmask = INPUT_UPDATE_BIT(REFLASH_PROGRESS_UPDATE),
};

void reflash_checkin(void) {
    pvdx_task_t *current = get_current_task();
    if (current != NULL && current->has_registered) {
        watchdog_checkin(current);
    }
}

#ifdef NO_MRAM
// A NO_MRAM build has no golden copy to check against or repair from (and no crc32), so a scan does nothing
status_t reflash_bootloaders(void) {
    info("reflash: NO_MRAM build, skipping the bootloader check\n");
    return SUCCESS;
}
#else
    #define BOOTLOADER_CRC_SIZE (FLASH_STAGE2_SIZE - sizeof(uint32_t))

static uint8_t slot_buffer[FLASH_STAGE2_SIZE] __attribute__((aligned(4)));

// A slot (FLASH_STAGE2_SIZE bytes) ends with the CRC32 of the rest. Shaped as an mram_copy_check_t.
static bool slot_crc_valid(const void *data, uint32_t size) {
    if (size != FLASH_STAGE2_SIZE) {
        return false;
    }
    uint32_t stored_crc;
    memcpy(&stored_crc, (const uint8_t *)data + BOOTLOADER_CRC_SIZE, sizeof(stored_crc));
    return crc32(data, BOOTLOADER_CRC_SIZE) == stored_crc;
}

// Only this task calls the scan; MRAM/SPI initialization belongs to OS startup.
status_t reflash_bootloaders(void) {
    status_t result = SUCCESS;
    // Slot 0 is preboot; slots 1 through 8 are individually linked stage-2 copies.
    for (uint32_t index = 0; index <= FLASH_STAGE2_COUNT; index++) {
        uint32_t address = FLASH_STAGE1_ADDR + index * FLASH_STAGE2_SIZE;
        reflash_checkin();
        bool no_ecc_error = flash_read_bootloader_block(address, slot_buffer);
        if (no_ecc_error && slot_crc_valid(slot_buffer, sizeof(slot_buffer))) {
            continue;
        }
        warning("reflash: slot %u has %s; checking MRAM\n", (unsigned int)index, no_ecc_error ? "bad CRC" : "ECC error");
        if (!mram_bootloader_copy_read(address - FLASH_STAGE1_ADDR, slot_buffer, sizeof(slot_buffer), slot_crc_valid)) {
            warning("reflash: slot %u has no MRAM copy that reads and passes its CRC; flash unchanged\n", (unsigned int)index);
            result = ERROR_READ_FAILED;
            continue;
        }
        // A corrected single-bit ECC error still reads back matching MRAM, but a second flip in the same quad-word would
        // make it uncorrectable, so a stage-2 copy with any ECC error is rewritten (as stage 2 does for OS blocks).
        // Rewriting stage 1 risks bricking the board if reset mid-write, so stage 1 is rewritten only when flash really
        // differs, and a corrected error there is left in place.
        const bool is_stage1 = (address == FLASH_STAGE1_ADDR); // slot 0
        if ((is_stage1 || no_ecc_error) && flash_bootloader_block_matches(address, slot_buffer)) {
            if (no_ecc_error) {
                info("reflash: slot %u already matches its golden copy; flash unchanged\n", (unsigned int)index);
            } else {
                warning("reflash: stage 1 has a corrected ECC error but matches its golden copy; left in place, since rewriting "
                        "it risks bricking the board\n");
            }
            continue;
        }

        // NVM commands/cache settings are shared, so nothing else may run while the slot is rewritten. The critical section
        // masks interrupts up to configMAX_SYSCALL_INTERRUPT_PRIORITY as well as task switches; the driver only touches
        // registers, times out with DWT cycles (not ticks) and pets the hardware watchdog itself.
        taskENTER_CRITICAL();
        bool programmed = flash_program_bootloader_block(address, slot_buffer);
        taskEXIT_CRITICAL();
        if (!programmed || !flash_read_bootloader_block(address, slot_buffer) || !slot_crc_valid(slot_buffer, sizeof(slot_buffer))) {
            warning("reflash: slot %u repair failed%s\n", (unsigned int)index,
                    flash_nvm_timed_out() ? " (NVM controller stopped responding; no flash writes until the next reset)" : "");
            result = ERROR_WRITE_FAILED;
        } else {
            info("reflash: slot %u repaired and verified\n", (unsigned int)index);
        }
        reflash_checkin();
        vTaskDelay(1);
    }
    return result;
}
#endif // NO_MRAM

command_t get_reflash_check_command(void) {
    return (command_t){
        .target = p_reflash_task,
        .operation = OPERATION_REFLASH_CHECK,
        .data_type = CMD_DATA_NONE,
        .result = NO_STATUS_RETURN,
    };
}

void exec_command_reflash(command_t *const command) {
    if (command->target != p_reflash_task || command->data_type != CMD_DATA_NONE || command->operation != OPERATION_REFLASH_CHECK) {
        fatal("reflash: Invalid scan command\n");
        return;
    }

    command->result = reflash_bootloaders();
    if (command->result != SUCCESS) {
        warning("reflash: Scan finished with repair errors (status %d)\n", command->result);
    }
    reflash_report_completion();
}

QueueHandle_t init_reflash(void) {
    QueueHandle_t queue = xQueueCreateStatic(COMMAND_QUEUE_MAX_COMMANDS, COMMAND_QUEUE_ITEM_SIZE, reflash_mem.command_queue_buffer,
                                             &reflash_mem.command_queue);
    if (queue == NULL) {
        fatal("reflash: Failed to create command queue\n");
    }
    return queue;
}

void reflash_report_completion(void) {
    // Completion means the scan finished, including any logged repair failures.
    reflash_inputs.new_values.reflash_in_progress = false; // lets STATE_REFLASH return to IDLE
    command_t update = get_state_input_update_command(&reflash_inputs);
    const status_t status = enqueue_command(&update);
    if (status != SUCCESS) {
        warning("reflash: Failed to enqueue completion update (status %d)\n", status);
    }
}
