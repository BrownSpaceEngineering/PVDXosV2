#ifndef MRAM_MAP_H
#define MRAM_MAP_H

/*
 * Where PVDXos keeps data in MRAM, and the only way PVDXos should reach it. Each user gets a fixed region, and
 * offsets are relative to that region, so a bug in one user can't overwrite another's data or the bootloader's golden
 * copy. Calls from different tasks are serialized by a mutex.
 *
 * Addresses are fixed rather than packed, so growing one region never moves the others: data saved by one build is
 * still found by the next. To add a region, take free space after the last one, add it to mram_region_t and to the
 * table and checks in mram_map.c.
 *
 *   0x000000  bootloader golden copy of the flash OS image (MRAM_OS_ADDR)        512 KB
 *   0x080000  bootloader golden copy of the bootloaders (MRAM_BOOTLOADER_ADDR)    72 KB
 *   0x092000  unused guard                                                         4 KB
 *   0x093000  MRAM_REGION_BURN_RECORD                                              4 KB
 *   0x094000  MRAM_REGION_ADCS                                                     4 KB
 *   0x095000  MRAM_REGION_PEROVSKITE                                              32 KB
 *   0x09D000  MRAM_REGION_DISPLAY                                                 12 KB
 *   0x0A0000  unused                                                               4 KB
 *   0x0A1000  MRAM_REGION_CAMERA                                                 380 KB, to the end of the chip
 */

#include <stdbool.h>
#include <stdint.h>

#include "mram_driver.h"

#define MRAM_CHIP_SIZE (0x100000u) // EM008LX: 8 Mb
#define MRAM_CHIP_COUNT 3u         // Numbered 1 to MRAM_CHIP_COUNT, as in mram_status_t

#define MRAM_OS_START (0x093000u) // First address PVDXos may use

#define MRAM_BURN_RECORD_ADDRESS (0x093000u)
#define MRAM_BURN_RECORD_SIZE (0x1000u)
#define MRAM_ADCS_ADDRESS (0x094000u)
#define MRAM_ADCS_SIZE (0x1000u)
#define MRAM_PEROVSKITE_ADDRESS (0x095000u)
#define MRAM_PEROVSKITE_SIZE (0x8000u)
#define MRAM_DISPLAY_ADDRESS (0x09D000u)
#define MRAM_DISPLAY_SIZE (0x3000u) // One 256x64 4-bit image (8 KB) as a record, whose header takes it past 8 KB
#define MRAM_CAMERA_ADDRESS (0x0A1000u)
#define MRAM_CAMERA_SIZE (0x5F000u)

typedef enum {
    MRAM_REGION_BURN_RECORD, // burn.c's burn record, then main.c's reflash record
    MRAM_REGION_ADCS,        // TLE and UTC, see adcs_persist.c
    MRAM_REGION_PEROVSKITE,  // Sweep ring buffer, see perovskite_task.h
    MRAM_REGION_CAMERA,      // Last JPEG from capture_mram(), see arducam_driver.h
    MRAM_REGION_DISPLAY,     // The stored display image, see display_task.h
    MRAM_REGION_COUNT,
} mram_region_t;

// Bytes of MRAM a record takes beyond its payload
#define MRAM_RECORD_OVERHEAD (8u)

// mram_init(). Called once, by main.c before the scheduler starts; nothing else may call it or mram_init().
mram_status_t mram_map_init(void);
// Which chips work now: what mram_map_init() found, plus any chip the driver has since marked failed or degraded.
// Each change is also passed to telemetry as it happens
mram_status_t mram_map_status(void);

// Read or write `size` bytes at `offset` within `region`. Return false if the range doesn't fit in the region or the
// transfer fails. Reads are a bitwise majority vote of the healthy chips. If only two are healthy and they disagree,
// there is no checksum to say which is right, so the whole range is read from one chip: an OK chip before a degraded
// one, then the lowest-numbered, so repeated reads return the same copy. That copy is unchecked, so it is not written
// back to the other chip. Writes go to every healthy chip, and return false only if some page reached none of them.
bool mram_region_read(mram_region_t region, uint32_t offset, void *data, uint32_t size);
bool mram_region_write(mram_region_t region, uint32_t offset, const void *data, uint32_t size);

// Zeroes all of `region` on each chip in turn and reads it back, so any record in it fails mram_record_load(). Returns
// each chip's result as an mram_status_t: MRAM_STATE_OK if its region now reads back as zeros, MRAM_STATE_FAILED if
// the chip was already failed or its write or read-back failed. For the pre-flight wipe build (burn.c, WIPE_BURN_RECORD).
mram_status_t mram_region_erase(mram_region_t region);

// Checks data read from MRAM (e.g. against its stored CRC). Returns true if the data is good.
typedef bool (*mram_copy_check_t)(const void *data, uint32_t size);

// Read-only access to the bootloader's golden copy of stage 1 and the stage-2 copies (MRAM_BOOTLOADER_ADDR), for the
// reflash task. `offset` is from FLASH_STAGE1_ADDR; `size` must be a multiple of 256. The voted read is used if it
// passes `valid`; otherwise each chip is tried on its own and the first one whose copy passes is used, so a vote that
// can't decide (two chips that disagree) or decides wrong still finds a good copy. A chip whose copy fails is marked
// degraded. Returns false if the range is outside the copy or no copy passes. PVDXos never writes the copy: only the
// bootloader's MRAM refresh does.
bool mram_bootloader_copy_read(uint32_t offset, void *data, uint32_t size, mram_copy_check_t valid);

/*
 * Records: a payload of `size` bytes saved at `offset` within `region` with its size and a CRC, taking up
 * MRAM_RECORD_OVERHEAD + size bytes. A record saved with a different size is rejected, but one with the same size and
 * a different layout is not, so a payload whose layout changes should also change size or move.
 *
 * mram_record_save() writes the chips one after another, so a reset part way through leaves at most one chip torn.
 * Chips already marked failed are skipped, and a chip whose write fails is marked failed (and warned about). It returns
 * true if at least one chip took the record, since mram_record_load() needs only one good copy, and false if none did.
 *
 * mram_record_load() uses the first chip whose copy has the right size and CRC, then writes that copy back to
 * the other two, so one bad chip never leaves the record unprotected. It returns false, with `payload` overwritten,
 * if no chip has a valid copy.
 */
bool mram_record_save(mram_region_t region, uint32_t offset, const void *payload, uint32_t size);
bool mram_record_load(mram_region_t region, uint32_t offset, void *payload, uint32_t size);

/*
 * Finds the payload of a record saved with mram_record_save(), for a record too big to load into RAM at once: its
 * bytes can be read in pieces with mram_region_read() from *p_payload_offset within `region`. Returns false if the
 * record's header doesn't hold `size`. Only the header mram_region_read() returns (the voted one, or one chip's when
 * two chips disagree) is checked, not the CRC.
 */
bool mram_record_payload_offset(mram_region_t region, uint32_t offset, uint32_t size, uint32_t *p_payload_offset);

#endif // MRAM_MAP_H
