/**
 * mram_map.c
 *
 * PVDXos's MRAM regions, region-checked access to them, a mutex so tasks don't interleave SPI transactions, and
 * records that fall back to another chip when one chip's copy is bad. See mram_map.h for the layout.
 *
 * Created: November 7, 2026
 * Authors: PVDX
 */

#include "mram_map.h"

#include <FreeRTOS.h>
#include <semphr.h>
#include <string.h>
#include <task.h>

#include "image_format.h"
#include "logging.h"
#include "state_machine.h"
#include "telemetry/telemetry.h"

#define MRAM_PAGE_BYTES 256u // The driver's voting unit: mram_read_bytes() sizes must be a multiple of it

_Static_assert(MRAM_OS_ADDR + MRAM_OS_SIZE <= MRAM_OS_START, "PVDXos regions must start after the golden copies");
_Static_assert(MRAM_BOOTLOADER_ADDR + MRAM_BOOTLOADER_SIZE <= MRAM_OS_START, "PVDXos regions must start after the golden copies");
_Static_assert(MRAM_BURN_RECORD_ADDRESS >= MRAM_OS_START, "MRAM regions overlap");
_Static_assert(MRAM_ADCS_ADDRESS >= MRAM_BURN_RECORD_ADDRESS + MRAM_BURN_RECORD_SIZE, "MRAM regions overlap");
_Static_assert(MRAM_PEROVSKITE_ADDRESS >= MRAM_ADCS_ADDRESS + MRAM_ADCS_SIZE, "MRAM regions overlap");
_Static_assert(MRAM_DISPLAY_ADDRESS >= MRAM_PEROVSKITE_ADDRESS + MRAM_PEROVSKITE_SIZE, "MRAM regions overlap");
_Static_assert(MRAM_CAMERA_ADDRESS >= MRAM_DISPLAY_ADDRESS + MRAM_DISPLAY_SIZE, "MRAM regions overlap");
_Static_assert(MRAM_CAMERA_ADDRESS + MRAM_CAMERA_SIZE <= MRAM_CHIP_SIZE, "MRAM regions must fit in the chip");
_Static_assert(MRAM_REGION_COUNT == 5, "Add the new region to the table and checks above");

static const struct {
    uint32_t address;
    uint32_t size;
} regions[MRAM_REGION_COUNT] = {
    [MRAM_REGION_BURN_RECORD] = {MRAM_BURN_RECORD_ADDRESS, MRAM_BURN_RECORD_SIZE},
    [MRAM_REGION_ADCS] = {MRAM_ADCS_ADDRESS, MRAM_ADCS_SIZE},
    [MRAM_REGION_PEROVSKITE] = {MRAM_PEROVSKITE_ADDRESS, MRAM_PEROVSKITE_SIZE},
    [MRAM_REGION_CAMERA] = {MRAM_CAMERA_ADDRESS, MRAM_CAMERA_SIZE},
    [MRAM_REGION_DISPLAY] = {MRAM_DISPLAY_ADDRESS, MRAM_DISPLAY_SIZE},
};

typedef struct {
    uint32_t size; // Bytes of payload following this header
    uint32_t crc;  // crc32() of the payload
} mram_record_header_t;

_Static_assert(sizeof(mram_record_header_t) == MRAM_RECORD_OVERHEAD, "MRAM_RECORD_OVERHEAD must match the record header");

/* ---------- LOCKING ---------- */

static StaticSemaphore_t mutex_storage;
static SemaphoreHandle_t mutex = NULL;

// Returns whether it took the mutex. Before the scheduler starts there is only one thread, so there is nothing to
// serialize. Must not be called with the scheduler suspended.
static bool lock(void) {
    if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) {
        return false;
    }
    if (mutex == NULL) {
        vTaskSuspendAll();
        if (mutex == NULL) {
            mutex = xSemaphoreCreateMutexStatic(&mutex_storage);
        }
        (void)xTaskResumeAll();
    }
    xSemaphoreTake(mutex, portMAX_DELAY);
    return true;
}

// The chip states telemetry last got from here. The driver marks a chip failed (or degraded) as it goes, so after each
// operation the live states are passed on if they changed: a chip lost after boot shows in the next beacon, not only
// after a reboot. check_mram() publishes them at boot.
static mram_status_t published_status = 0;

static void unlock(bool locked) {
    const mram_status_t status = mram_get_status();
    if (status != published_status) {
        published_status = status;
        telemetry_update_mram_status(status);
    }
    if (locked) {
        xSemaphoreGive(mutex);
    }
}

/* ---------- REGIONS ---------- */

// Finds the MRAM address of `size` bytes at `offset` in `region`, if they fit there
static bool region_address(mram_region_t region, uint32_t offset, uint32_t size, uint32_t *p_address) {
    if (state_machine_get_current_state() == STATE_LOW_POWER_IDLE || region >= MRAM_REGION_COUNT || offset > regions[region].size ||
        size > regions[region].size - offset) {
        return false;
    }
    *p_address = regions[region].address + offset;
    return true;
}

mram_status_t mram_map_init(void) {
    published_status = mram_init();
    return published_status;
}

/*
 * Reads all of [address, address + size) from one chip, for when two chips are left and they disagree. Nothing here
 * has a checksum, so there is no way to tell which copy is right: take a chip that has never been caught with wrong
 * data (OK) before a degraded one, and the lowest-numbered of those, so repeated reads keep returning the same copy.
 * The copy is unchecked, so it is not written back to the other chip and neither chip is marked degraded. Returns
 * true on success. Callers hold the lock.
 */
static bool read_one_chip(uint32_t address, uint8_t *data, uint32_t size) {
    static const uint8_t preferred_states[] = {MRAM_STATE_OK, MRAM_STATE_DEGRADED};
    for (uint8_t i = 0; i < sizeof(preferred_states); i++) {
        for (uint8_t mram = 1; mram <= MRAM_CHIP_COUNT; mram++) {
            // Re-read the status each time: a chip whose read fails is marked failed by the driver.
            if (get_mram_state(mram_get_status(), mram) == preferred_states[i] && !mram_read_module(mram, address, data, size)) {
                warning("mram: chips disagree at 0x%lx with no third to vote; using MRAM%u unchecked\n", (unsigned long)address, mram);
                return true;
            }
        }
    }
    return false;
}

// The driver votes over whole 256-byte pages, so read any size as whole pages plus, for the remainder, the last
// 256 bytes ending at `address + size` (all PVDXos regions start well past address 256). If the vote can't decide
// (two chips that disagree), the whole range is read from one chip instead. Returns true on success. Callers hold the
// lock.
static bool read_any_size(uint32_t address, uint8_t *data, uint32_t size) {
    static uint8_t tail[MRAM_PAGE_BYTES];
    bool replicas_differ = false;
    uint32_t whole = size - size % MRAM_PAGE_BYTES;
    if (whole > 0u && mram_read_bytes(address, data, whole, &replicas_differ)) {
        return replicas_differ && read_one_chip(address, data, size);
    }
    uint32_t rest = size - whole;
    if (rest == 0u) {
        return true;
    }
    if (mram_read_bytes(address + size - MRAM_PAGE_BYTES, tail, MRAM_PAGE_BYTES, &replicas_differ)) {
        return replicas_differ && read_one_chip(address, data, size);
    }
    memcpy(data + whole, tail + MRAM_PAGE_BYTES - rest, rest);
    return true;
}

mram_status_t mram_map_status(void) {
    return mram_get_status();
}

bool mram_region_read(mram_region_t region, uint32_t offset, void *data, uint32_t size) {
    uint32_t address;
    if (!region_address(region, offset, size, &address)) {
        return false;
    }
    bool locked = lock();
    bool success = read_any_size(address, data, size);
    unlock(locked);
    return success;
}

bool mram_region_write(mram_region_t region, uint32_t offset, const void *data, uint32_t size) {
    uint32_t address;
    if (!region_address(region, offset, size, &address)) {
        return false;
    }
    bool locked = lock();
    bool success = !mram_write_bytes(address, data, size);
    unlock(locked);
    return success;
}

// Chip by chip rather than through mram_write_bytes(), so that the result says which chips were wiped
mram_status_t mram_region_erase(mram_region_t region) {
    static const uint8_t zeros[MRAM_PAGE_BYTES] = {0};
    static uint8_t read_back[MRAM_PAGE_BYTES];
    mram_status_t result = 0;
    uint32_t address;
    if (region >= MRAM_REGION_COUNT || !region_address(region, 0, regions[region].size, &address)) {
        for (uint8_t mram = 1; mram <= MRAM_CHIP_COUNT; mram++) {
            set_mram_state(&result, mram, MRAM_STATE_FAILED);
        }
        return result;
    }

    bool locked = lock();
    for (uint8_t mram = 1; mram <= MRAM_CHIP_COUNT; mram++) {
        bool erased = true;
        for (uint32_t offset = 0; erased && offset < regions[region].size; offset += MRAM_PAGE_BYTES) {
            uint32_t chunk = regions[region].size - offset < MRAM_PAGE_BYTES ? regions[region].size - offset : MRAM_PAGE_BYTES;
            erased = !mram_write_module(mram, address + offset, zeros, chunk) &&
                !mram_read_module(mram, address + offset, read_back, chunk) && memcmp(read_back, zeros, chunk) == 0;
        }
        set_mram_state(&result, mram, erased ? MRAM_STATE_OK : MRAM_STATE_FAILED);
    }
    unlock(locked);
    return result;
}

// Like the bootloader's mram_read_verified(), but never writes back: only the bootloader's MRAM refresh writes the copy
bool mram_bootloader_copy_read(uint32_t offset, void *data, uint32_t size, mram_copy_check_t valid) {
    if (offset > MRAM_BOOTLOADER_SIZE || size > MRAM_BOOTLOADER_SIZE - offset) {
        return false;
    }
    uint32_t address = MRAM_BOOTLOADER_ADDR + offset;
    bool locked = lock();
    bool verified = !mram_read_bytes(address, data, size, NULL) && valid(data, size);
    // The vote failed or picked wrong (two chips that disagree, or the same bit flipped in two): let the check choose
    for (uint8_t mram = 1; !verified && mram <= MRAM_CHIP_COUNT; mram++) {
        if (mram_read_module(mram, address, data, size)) {
            continue; // Unreadable: the driver marked it failed
        }
        verified = valid(data, size);
        if (!verified) {
            mram_mark_degraded(mram); // Readable, but its own copy is wrong
        } else {
            warning("mram: bootloader copy at 0x%lx failed the vote; using MRAM%u, which passed its check\n", (unsigned long)address, mram);
        }
    }
    unlock(locked);
    return verified;
}

/* ---------- RECORDS ---------- */

static bool record_address(mram_region_t region, uint32_t offset, uint32_t size, uint32_t *p_address) {
    return size <= MRAM_CHIP_SIZE && region_address(region, offset, MRAM_RECORD_OVERHEAD + size, p_address);
}

static bool write_record_to_chip(uint8_t mram, uint32_t address, const mram_record_header_t *p_header, const void *payload) {
    return !mram_write_module(mram, address, (const uint8_t *)p_header, sizeof(*p_header)) &&
        !mram_write_module(mram, address + sizeof(*p_header), payload, p_header->size);
}

bool mram_record_save(mram_region_t region, uint32_t offset, const void *payload, uint32_t size) {
    uint32_t address;
    if (!record_address(region, offset, size, &address)) {
        return false;
    }
    const mram_record_header_t header = {.size = size, .crc = crc32(payload, size)};

    // Every chip still working gets a copy; one that fails here is marked failed by the driver and skipped from then
    // on, as one already marked failed is. mram_record_load() takes any chip's copy that passes its CRC, so a single
    // copy is a saved record: requiring all three would make one dead chip fail every save (2026-12-27 flatsat, MRAM1)
    bool locked = lock();
    uint8_t copies = 0;
    for (uint8_t mram = 1; mram <= MRAM_CHIP_COUNT; mram++) {
        const uint8_t state = get_mram_state(mram_get_status(), mram);
        const bool was_usable = state == MRAM_STATE_OK || state == MRAM_STATE_DEGRADED;
        if (write_record_to_chip(mram, address, &header, payload)) {
            copies++;
        } else if (was_usable) {
            warning("mram: MRAM%u failed writing a record at 0x%lx; skipped from now on\n", mram, (unsigned long)address);
        }
    }
    unlock(locked);
    return copies > 0;
}

bool mram_record_load(mram_region_t region, uint32_t offset, void *payload, uint32_t size) {
    uint32_t address;
    if (!record_address(region, offset, size, &address)) {
        return false;
    }

    bool locked = lock();
    mram_record_header_t header;
    uint8_t good_chip = 0;
    for (uint8_t mram = 1; mram <= MRAM_CHIP_COUNT && good_chip == 0; mram++) {
        if (!mram_read_module(mram, address, (uint8_t *)&header, sizeof(header)) && header.size == size &&
            !mram_read_module(mram, address + sizeof(header), payload, size) && crc32(payload, size) == header.crc) {
            good_chip = mram;
        }
    }

    if (good_chip > 1) {
        warning("mram: record at 0x%lx is bad on chip(s) before MRAM%u\n", (unsigned long)address, good_chip);
    }
    if (good_chip != 0) {
        for (uint8_t mram = 1; mram <= MRAM_CHIP_COUNT; mram++) {
            if (mram != good_chip) {
                (void)write_record_to_chip(mram, address, &header, payload);
            }
        }
    }
    unlock(locked);
    return good_chip != 0;
}

bool mram_record_payload_offset(mram_region_t region, uint32_t offset, uint32_t size, uint32_t *p_payload_offset) {
    uint32_t address;
    mram_record_header_t header;
    if (!record_address(region, offset, size, &address) || !mram_region_read(region, offset, &header, sizeof(header)) ||
        header.size != size) {
        return false;
    }
    *p_payload_offset = offset + sizeof(header);
    return true;
}
