#ifndef FLASH_DRIVER_H
#define FLASH_DRIVER_H

// Shared by the bootloader and PVDXos: src/drivers/flash/flash_driver.[ch] are symlinks to this file.

#include <stdbool.h>
#include <stdint.h>

#include "image_format.h"

#define FLASH_REPAIR_BLOCK_SIZE IMAGE_BLOCK_SIZE
#define FLASH_REPAIR_BLOCK_COUNT FLASH_OS_BLOCK_COUNT
#define FLASH_REPAIR_PAGE_SIZE (512u)

void flash_disable_caches(void);
void flash_enable_caches(void);
bool flash_program_block(uint32_t address, const uint8_t *data);

// True once the NVM controller has failed to become ready within its timeout. It stays set until the next reset (only
// a reset clears a stuck controller), and every flash write fails at once while it is set.
bool flash_nvm_timed_out(void);

// Limited to aligned slots 0..8. The read returns false on either ECC error type.

// Serialize NVM access; programming must execute from bank B or RAM.
bool flash_read_bootloader_block(uint32_t address, uint8_t *data);
bool flash_program_bootloader_block(uint32_t address, const uint8_t *data);
// True if the slot holds exactly `data` with no dual ECC error (a single error reads back corrected).
bool flash_bootloader_block_matches(uint32_t address, const uint8_t *data);

/**
 * \brief Reads the `ECCERR` register on flash, which automatically clears it.
 * \returns Refer to 25.8.11 in the SAMD51 data sheet.
 * \warning Reading the `ECCERR` register clears it.
 */
uint32_t get_eccerr_status(void);

/**
 * \brief Whether a raw `ECCERR` value holds an error inside [address, address + size).
 * \note ECCERR.ADDR is the byte address (flash starts at 0) of the 16-byte quad-word that failed, so keep ranges
 * quad-word aligned. Errors elsewhere, e.g. from instruction fetches, are ignored.
 */
bool flash_ecc_error_in_range(uint32_t eccerr, uint32_t address, uint32_t size);

#endif
