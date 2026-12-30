/*
  _ __      _ _   __ _    _ __
 | '  \    | '_| / _` |  | '  \
 |_|_|_|  _|_|_  \__,_|  |_|_|_|
_|"""""|_|"""""|_|"""""|_|"""""|
"`-0-0-'"`-0-0-'"`-0-0-'"`-0-0-'

 * EM008LX MRAM Test - Metro Grand Central M4 (SAMD51)
 * Using Atmel START SPI driver (spi_m_sync)
 *
 * Features:
 * - Reads Device ID
 * - Disables Block Protection
 * - Writes/Reads/Verifies Data
 * - Reads and decodes Status Flag Register

 Considerations:
 - using triplicated variables for important stuff
 - block protection?
 */
#include "mram_driver.h"

#include "peripheral_clk_config.h" // CONF_GCLK_SERCOM0_CORE_FREQUENCY
#include "watchdog_driver.h"
#ifdef FAULT_MRAM // PVDXos dev and test builds only (src/Makefile): the bootloader never defines it
#include <string.h>
#include "fault_inject.h"
#endif

// SPI clock for all three chips. Set here rather than in ASF so the bootloader and PVDXos agree: their generated
// configs differ (PVDXos's ASF/config/hpl_sercom_config.h has SERCOM0 at 50 kHz).
#define MRAM_SPI_HZ 1000000u

// MRAM Command Bytes
#define CMD_WREN 0x06   // Write Enable
#define CMD_RDSR 0x05   // Read Status Register
#define CMD_WRSR 0x01   // Write Status Register
#define CMD_READ 0x03   // Read Data
#define CMD_WRITE 0x02  // Write Data
#define CMD_RDID 0x9F   // Read Device ID
#define CMD_RDNVOL 0xB5 // Read Nonvolatile Register
#define CMD_RDVOL 0x85  // Read Volatile Register
#define CMD_WRVOL 0x81  // Write Volatile Register
#define CMD_RDFSR 0x70  // Read Flag Status Register
#define CMD_CLFSR 0x50  // Clear Flag Status Register

#define MRAM_STATUS_WIP 0x01u
#define MRAM_STATUS_WEL 0x02u
#define MRAM_STATUS_BP_MASK 0x5Cu // BP[3:0] is SR[6,4:2], not a contiguous field.
#define MRAM_FLAG_READY 0x80u
#define MRAM_FLAG_ERRORS 0x3Au
#define MRAM_READY_TIMEOUT_MS 20u
#define MRAM_READY_QUICK_POLLS 20u // Status reads (~50 us each at 1 MHz) before falling back to 1 ms waits
#define MRAM_SPI_CHUNK_SIZE 512u
// Device page: in NOR page mode a WRITE wraps within one, so public writes never cross a page boundary.
// Also the unit of majority voting in mram_read_bytes.
#define MRAM_PAGE_SIZE 256u

#define PMM_REG 8            // Persistent Memory Mode register
#define PMM_WRITE_MODE 0x01u // Register 8 bit 0: 1 = persistent memory mode (bit 1 is RPE, unrelated)

typedef enum {
    MRAM_INIT_OK = 0,                    // No issues
    MRAM_INIT_BAD_ID = 1u << 1,          // Device ID does not match expected value
    MRAM_INIT_FAIL_BLOCK_PROT = 1u << 2, // Block protection not disabled
    MRAM_INIT_FAIL_PERSIST = 1u << 3,    // Persistence mode not enabled
} mram_init_status_t;

static mram_status_t mram_module_status;

static bool mram_module_usable(uint8_t mram) {
    uint8_t state = get_mram_state(mram_module_status, mram);
    return state == MRAM_STATE_OK || state == MRAM_STATE_DEGRADED;
}

// ---------------------- SPI Helpers ----------------------
// MRAM failure is reported per module through mram_status_t (MRAM_STATE_FAILED), never by halting: MRAM is optional
// for booting, and a hang-until-watchdog-reset would boot-loop on a persistent MRAM fault.

// Module numbers are always 1-3 (the driver's own loops); anything else selects nothing.
static inline void mram_select(uint8_t mram) {
    if (mram == 1) {
        gpio_set_pin_level(MRAM1_CS, false);
    } else if (mram == 2) {
        gpio_set_pin_level(MRAM2_CS, false);
    } else if (mram == 3) {
        gpio_set_pin_level(MRAM3_CS, false);
    }
}

static inline void mram_deselect(uint8_t mram) {
    if (mram == 1) {
        gpio_set_pin_level(MRAM1_CS, true);
    } else if (mram == 2) {
        gpio_set_pin_level(MRAM2_CS, true);
    } else if (mram == 3) {
        gpio_set_pin_level(MRAM3_CS, true);
    }
}

bool spi_write(const uint8_t *data, uint32_t len) {
    struct spi_xfer xfer = {.txbuf = (uint8_t *)data, .rxbuf = NULL, .size = len};
    // The development boot mirror is 512 KiB: at 50 kHz a single transfer exceeds the watchdog period.
    // Chunk only the HAL calls, not the MRAM transaction; the caller keeps CS asserted throughout.
    while (len > 0u) {
        xfer.size = len > MRAM_SPI_CHUNK_SIZE ? MRAM_SPI_CHUNK_SIZE : len;
        if (spi_m_sync_transfer(&SPI_MRAM, &xfer) != (int32_t)xfer.size) {
            return false;
        }
        xfer.txbuf += xfer.size;
        len -= xfer.size;
        watchdog_pet();
    }
    return true;
}

bool spi_read(uint8_t *data, uint32_t len) {
    struct spi_xfer xfer = {.txbuf = NULL, .rxbuf = data, .size = len};
    while (len > 0u) {
        xfer.size = len > MRAM_SPI_CHUNK_SIZE ? MRAM_SPI_CHUNK_SIZE : len;
        if (spi_m_sync_transfer(&SPI_MRAM, &xfer) != (int32_t)xfer.size) {
            return false;
        }
        xfer.rxbuf += xfer.size;
        len -= xfer.size;
        watchdog_pet();
    }
    return true;
}

// ---------------------- MRAM Commands ----------------------
// spi_write, spi_read and write_enable stay external for src/tests/mram_factory_init.c; the rest are file-local
// (this file is also linked into the OS, whose global namespace is shared with linalg/ADCS).

static bool mram_read_register(uint8_t mram, uint8_t cmd, uint8_t *value) {
    mram_select(mram);
    bool success = spi_write(&cmd, 1) && spi_read(value, 1);
    mram_deselect(mram);
    return success;
}

static bool mram_wait_ready(uint8_t mram) {
    // WIP is only set for a very short time after a write (datasheet: writes are very fast), so check a few times before
    // waiting a whole millisecond between checks
    for (unsigned int quick = 0; quick < MRAM_READY_QUICK_POLLS; quick++) {
        uint8_t status = 0;
        if (!mram_read_register(mram, CMD_RDSR, &status)) {
            return false;
        }
        if ((status & MRAM_STATUS_WIP) == 0u) {
            return true;
        }
    }
    for (unsigned int elapsed = 0; elapsed < MRAM_READY_TIMEOUT_MS; elapsed++) {
        uint8_t status = 0;
        if (!mram_read_register(mram, CMD_RDSR, &status)) {
            return false;
        }
        if ((status & MRAM_STATUS_WIP) == 0u) {
            return true;
        }
        delay_ms(1);
    }
    return false;
}

static bool mram_clear_flags(uint8_t mram) {
    uint8_t cmd = CMD_CLFSR;
    mram_select(mram);
    bool success = spi_write(&cmd, 1);
    mram_deselect(mram);
    return success;
}

static bool mram_operation_okay(uint8_t mram) {
    uint8_t flags = 0;
    return mram_wait_ready(mram) && mram_read_register(mram, CMD_RDFSR, &flags) &&
        (flags & (MRAM_FLAG_READY | MRAM_FLAG_ERRORS)) == MRAM_FLAG_READY;
}

bool write_enable(uint8_t mram) {
    uint8_t cmd = CMD_WREN;
    mram_select(mram);
    bool success = spi_write(&cmd, 1);
    mram_deselect(mram);
    uint8_t status = 0;
    return success && mram_read_register(mram, CMD_RDSR, &status) && (status & MRAM_STATUS_WEL) != 0u;
}

static bool write_status(uint8_t mram, uint8_t value) {
    uint8_t buf[2] = {CMD_WRSR, value};
    if (!mram_wait_ready(mram) || !mram_clear_flags(mram) || !write_enable(mram)) {
        return false;
    }
    mram_select(mram);
    bool success = spi_write(buf, 2);
    mram_deselect(mram);
    return success && mram_operation_okay(mram);
}

#ifdef FAULT_MRAM
static const char *const fault_chip_names[] = {"", "mram1", "mram2", "mram3"};

// Whether injected faults apply to this chip (FAULT_MRAM_CHIP: only that one)
static bool fault_chip(uint8_t mram) {
#ifdef FAULT_MRAM_CHIP
    return mram == FAULT_MRAM_CHIP;
#else
    return mram >= 1u && mram <= 3u;
#endif
}
#endif

static bool read_bytes(uint8_t mram, uint32_t address, uint8_t *data, uint32_t size) {
    watchdog_pet();
    if (!mram_wait_ready(mram)) {
        return false;
    }

    uint8_t cmd[4] = {CMD_READ, (uint8_t)(address >> 16), (uint8_t)(address >> 8), (uint8_t)(address)};
    mram_select(mram);
    bool success = spi_write(cmd, 4) && spi_read(data, size);
    mram_deselect(mram);
#ifdef FAULT_MRAM
    if (success && fault_chip(mram)) {
        static const uint32_t kinds = FAULT_BIT(FAULT_FAIL) | FAULT_BIT(FAULT_FLIP) | FAULT_BIT(FAULT_ZEROS) | FAULT_BIT(FAULT_DELAY);
        success = fault_inject(fault_chip_names[mram], FAULT_MRAM, kinds, data, size, NULL) != FAULT_FAIL;
    }
#endif

    watchdog_pet();
    return success;
}

static bool write_bytes(uint8_t mram, uint32_t address, const uint8_t *data, uint32_t size) {
    watchdog_pet();

    uint8_t hdr[4] = {CMD_WRITE, (uint8_t)(address >> 16), (uint8_t)(address >> 8), (uint8_t)(address)};
    if (!mram_wait_ready(mram) || !mram_clear_flags(mram) || !write_enable(mram)) {
        return false;
    }
#ifdef FAULT_MRAM
    if (fault_chip(mram)) {
        // A FLIP goes into a copy (the caller's data is const and may be written to the other chips). Writes are at most
        // one 256-byte page from the public functions; a longer one (test_mram) can't flip and stalls instead
        static uint8_t flipped[256];
        const bool copied = size <= sizeof(flipped);
        if (copied) {
            memcpy(flipped, data, size);
        }
        static const uint32_t kinds = FAULT_BIT(FAULT_FAIL) | FAULT_BIT(FAULT_FLIP) | FAULT_BIT(FAULT_DROP) | FAULT_BIT(FAULT_DELAY);
        const fault_kind_t fault = fault_inject(fault_chip_names[mram], FAULT_MRAM, kinds, copied ? flipped : NULL, copied ? size : 0u, NULL);
        if (fault == FAULT_FAIL) {
            watchdog_pet();
            return false;
        }
        if (fault == FAULT_DROP) { // Reported written; the chip keeps its old data
            watchdog_pet();
            return true;
        }
        if (fault == FAULT_FLIP) {
            data = flipped;
        }
    }
#endif
    mram_select(mram);
    bool success = spi_write(hdr, 4) && spi_write(data, size);
    mram_deselect(mram);
    success = success && mram_operation_okay(mram);

    watchdog_pet();
    return success;
}

static uint8_t read_nonvol_reg(uint8_t mram, uint8_t reg) {
    uint8_t cmd[4] = {CMD_RDNVOL, 0, 0, reg};
    uint8_t reg_val = 0;
    mram_select(mram);
    spi_write(cmd, 4);
    spi_read(&reg_val, 1);
    mram_deselect(mram);
    return reg_val;
}

static uint8_t read_vol_reg(uint8_t mram, uint8_t reg) {
    uint8_t cmd[4] = {CMD_RDVOL, 0, 0, reg};
    uint8_t reg_val = 0;
    mram_select(mram);
    spi_write(cmd, 4);
    spi_read(&reg_val, 1);
    mram_deselect(mram);
    return reg_val;
}

static void write_vol_reg(uint8_t mram, uint8_t reg, uint8_t reg_val) {
    uint8_t cmd[4] = {CMD_WRVOL, 0, 0, reg};
    write_enable(mram);
    mram_select(mram);
    spi_write(cmd, 4);
    spi_write(&reg_val, 1);
    mram_deselect(mram);
}

// ---------------------- Core Operations ----------------------

static mram_init_status_t check_device_id(uint8_t mram) {
    uint8_t cmd = CMD_RDID;
    uint8_t id[3] = {0};
    mram_select(mram);
    bool success = spi_write(&cmd, 1) && spi_read(id, 3);
    mram_deselect(mram);

    if (!success || id[0] != 0x6B || id[1] != 0xBB || id[2] != 0x14) {
        // invalid device ID
        return MRAM_INIT_BAD_ID;
    } else {
        return MRAM_INIT_OK;
    }
}

static mram_init_status_t disable_block_protection(uint8_t mram) {
    uint8_t status = 0;
    if (!mram_wait_ready(mram) || !mram_read_register(mram, CMD_RDSR, &status)) {
        return MRAM_INIT_FAIL_BLOCK_PROT;
    }
    if ((status & MRAM_STATUS_BP_MASK) == 0u) {
        return MRAM_INIT_OK;
    }

    // WRSR is nonvolatile: preserve SR[7] and TB, and write only when BP bits are set.
    uint8_t unprotected_status = status & 0xA0u;
    if (!write_status(mram, unprotected_status) || !mram_read_register(mram, CMD_RDSR, &status) || (status & 0xFCu) != unprotected_status) {
        return MRAM_INIT_FAIL_BLOCK_PROT;
    }
    return MRAM_INIT_OK;
}

static mram_init_status_t set_persistent_mode(uint8_t mram) {
    uint8_t reg_val = read_nonvol_reg(mram, PMM_REG);

    if (!(reg_val & PMM_WRITE_MODE)) {
        reg_val |= PMM_WRITE_MODE;
        write_vol_reg(mram, PMM_REG, reg_val);
    }

    reg_val = read_vol_reg(mram, PMM_REG);
    if (!(reg_val & PMM_WRITE_MODE)) {
        // persistent mode not enabled
        return MRAM_INIT_FAIL_PERSIST;
    } else {
        return MRAM_INIT_OK;
    }
}

bool mram_write_bytes(uint32_t address, const uint8_t *data, uint32_t size) {
    // Split at device page boundaries (partial head, whole pages, partial tail) and write each page to every
    // healthy replica before moving on, so an interrupted write leaves the replicas differing by at most one page.
    while (size > 0u) {
        uint32_t chunk = MRAM_PAGE_SIZE - (address % MRAM_PAGE_SIZE);
        if (chunk > size) {
            chunk = size;
        }

        bool written = false;
        for (uint8_t mram = 1; mram <= 3; mram++) {
            if (!mram_module_usable(mram)) {
                continue;
            }
            if (write_bytes(mram, address, data, chunk)) {
                written = true;
            } else {
                set_mram_state(&mram_module_status, mram, MRAM_STATE_FAILED);
            }
        }
        if (!written) {
            return true; // No replica accepted this page.
        }

        address += chunk;
        data += chunk;
        size -= chunk;
    }
    return false;
}

void mram_mark_degraded(uint8_t mram) {
    if (mram >= 1u && mram <= 3u && get_mram_state(mram_module_status, mram) == MRAM_STATE_OK) {
        set_mram_state(&mram_module_status, mram, MRAM_STATE_DEGRADED);
    }
}

bool mram_read_module(uint8_t mram, uint32_t address, uint8_t *data, uint32_t size) {
    if (mram < 1u || mram > 3u || !mram_module_usable(mram)) {
        return true;
    }
    if (!read_bytes(mram, address, data, size)) {
        set_mram_state(&mram_module_status, mram, MRAM_STATE_FAILED);
        return true;
    }
    return false;
}

bool mram_write_module(uint8_t mram, uint32_t address, const uint8_t *data, uint32_t size) {
    if (mram < 1u || mram > 3u || !mram_module_usable(mram)) {
        return true;
    }
    while (size > 0u) {
        uint32_t chunk = MRAM_PAGE_SIZE - (address % MRAM_PAGE_SIZE);
        if (chunk > size) {
            chunk = size;
        }
        if (!write_bytes(mram, address, data, chunk)) {
            set_mram_state(&mram_module_status, mram, MRAM_STATE_FAILED);
            return true;
        }
        address += chunk;
        data += chunk;
        size -= chunk;
    }
    return false;
}

bool mram_read_bytes(uint32_t address, uint8_t *data, uint32_t size, bool *replicas_differ) {
    if (replicas_differ != NULL) {
        *replicas_differ = false;
    }
    if (size % MRAM_PAGE_SIZE != 0) {
        return true; // Read failed.
    }
    uint32_t npages = size / MRAM_PAGE_SIZE;

    // Static to keep 768 bytes off small PVDXos task stacks; callers serialize (mram_map.c's mutex in PVDXos).
    static uint8_t read_data[3][MRAM_PAGE_SIZE];
    for (uint32_t page = 0; page < npages; page++) {
        bool read_succeeded[3] = {false, false, false};
        uint8_t read_count = 0;
        for (uint8_t mram_idx = 1; mram_idx <= 3; mram_idx++) {
            if (mram_read_module(mram_idx, address + MRAM_PAGE_SIZE * page, read_data[mram_idx - 1], MRAM_PAGE_SIZE)) {
                continue;
            }
            read_succeeded[mram_idx - 1] = true;
            read_count++;
        }
        if (read_count == 0u) {
            return true;
        }

        bool any_error = false;
        for (uint16_t read_idx = 0; read_idx < MRAM_PAGE_SIZE; read_idx++) {
            uint8_t values[3];
            uint8_t value_count = 0;
            for (uint8_t module_index = 0; module_index < 3; module_index++) {
                if (read_succeeded[module_index]) {
                    values[value_count++] = read_data[module_index][read_idx];
                }
            }

            uint8_t voted_value;
            if (value_count == 1u) {
                voted_value = values[0];
            } else if (value_count == 2u) {
                if (values[0] != values[1]) {
                    if (replicas_differ != NULL) {
                        *replicas_differ = true;
                    }
                    return true; // Two copies cannot be voted on; the caller can pick one with mram_read_module.
                }
                voted_value = values[0];
            } else {
                voted_value = (values[0] & values[1]) | (values[1] & values[2]) | (values[0] & values[2]);
            }
            data[read_idx + MRAM_PAGE_SIZE * page] = voted_value;
            for (uint8_t module_index = 0; module_index < 3; module_index++) {
                if (read_succeeded[module_index] && read_data[module_index][read_idx] != voted_value) {
                    any_error = true;
                    mram_mark_degraded(module_index + 1u); // Outvoted (only possible with 3 replicas).
                }
            }
        }

        // No write-back here: a bitwise vote is wrong when two replicas flipped the same bit, and writing that to
        // every module would destroy the one good copy. The caller scrubs once the data passes its own check.
        if (any_error && replicas_differ != NULL) {
            *replicas_differ = true;
        }
    }
    return false; // Read succeeded.
}

// ---------------------- Main ----------------------

/**
 * @brief Initializes MRAM modules.
 * @return An `mram_status_t` with the status of the three MRAM modules.
 */
// spi_m_sync_set_baudrate() takes the BAUD register value, not a frequency, and only while the SPI is disabled
static void mram_spi_enable(void) {
    spi_m_sync_disable(&SPI_MRAM);
    spi_m_sync_set_baudrate(&SPI_MRAM, CONF_GCLK_SERCOM0_CORE_FREQUENCY / (2u * MRAM_SPI_HZ) - 1u);
    spi_m_sync_enable(&SPI_MRAM);
}

mram_status_t mram_init(void) {
    mram_spi_enable();

    gpio_set_pin_level(MRAM1_CS, true);
    gpio_set_pin_level(MRAM2_CS, true);
    gpio_set_pin_level(MRAM3_CS, true);

    delay_ms(50);

    mram_status_t status = 0;

    for (uint8_t mram = 1; mram <= 3; mram++) {
        mram_init_status_t init_status = MRAM_INIT_OK;
        init_status |= check_device_id(mram);
        if (init_status == MRAM_INIT_OK) {
            init_status |= disable_block_protection(mram);
        }
        if (init_status == MRAM_INIT_OK) {
            init_status |= set_persistent_mode(mram);
        }

        if (init_status == MRAM_INIT_OK) {
            set_mram_state(&status, mram, MRAM_STATE_OK);
        } else {
            set_mram_state(&status, mram, MRAM_STATE_FAILED);
        }
    }

    mram_module_status = status;
    return status;
}

mram_status_t mram_init_for_reads(void) {
    gpio_set_pin_level(MRAM1_CS, true);
    gpio_set_pin_level(MRAM2_CS, true);
    gpio_set_pin_level(MRAM3_CS, true);
    mram_spi_enable();
    delay_ms(50);

    mram_status_t status = 0;
    for (uint8_t mram = 1; mram <= 3; mram++) {
        bool available = check_device_id(mram) == MRAM_INIT_OK;
        set_mram_state(&status, mram, available ? MRAM_STATE_OK : MRAM_STATE_FAILED);
    }
    mram_module_status = status;
    return status;
}

mram_status_t mram_get_status(void) {
    return mram_module_status;
}

#if defined(UNITTEST) && defined(TEST_MRAM)
    #include <string.h>

    #include "logging.h"
    #include "tests/test.h"

    // Outside the bootloader's development flash mirror; deliberately cross 256-byte boundaries.
    #define MRAM_HW_TEST_ADDRESS 0x000800F0u
    #define MRAM_HW_TEST_SIZE 512u

static uint8_t read_status(uint8_t mram) {
    uint8_t status = 0xFF;
    mram_read_register(mram, CMD_RDSR, &status);
    return status;
}

static bool mram_test_compare(uint8_t mram, const uint8_t *actual, const uint8_t *expected) {
    for (unsigned int i = 0; i < MRAM_HW_TEST_SIZE; i++) {
        if (actual[i] != expected[i]) {
            warning("MRAM HW chip %u mismatch at %06lx: read=%02x expected=%02x\n", mram, (unsigned long)(MRAM_HW_TEST_ADDRESS + i),
                    actual[i], expected[i]);
            return false;
        }
    }
    return true;
}

void test_mram(void) {
    static uint8_t original[3][MRAM_HW_TEST_SIZE];
    static uint8_t expected[MRAM_HW_TEST_SIZE];
    static uint8_t actual[MRAM_HW_TEST_SIZE];
    bool saved[3] = {false};
    bool all_okay = true;

    spi_m_sync_enable(&SPI_MRAM);
    gpio_set_pin_level(MRAM1_CS, true);
    gpio_set_pin_level(MRAM2_CS, true);
    gpio_set_pin_level(MRAM3_CS, true);
    delay_ms(200);
    info("MRAM HW BEGIN: audit shared driver, 512 bytes/chip at %06lx\n", (unsigned long)MRAM_HW_TEST_ADDRESS);
    #ifdef MRAM_FACTORY_INIT
    extern bool mram_factory_initialize_all(void);
    bool factory_okay = mram_factory_initialize_all();
    PVDX_ASSERT_MSG(factory_okay, "MRAM verified factory initialization\n");
    if (!factory_okay) {
        info("MRAM HW END: FAIL (factory initialization)\n");
        return;
    }
    #endif

    for (uint8_t mram = 1; mram <= 3; mram++) {
        uint8_t cmd = CMD_RDID;
        uint8_t id[3] = {0};
        mram_select(mram);
        bool okay = spi_write(&cmd, 1) && spi_read(id, sizeof(id));
        mram_deselect(mram);
        okay = okay && id[0] == 0x6B && id[1] == 0xBB && id[2] == 0x14;
        info("MRAM HW chip %u ID=%02x %02x %02x: %s\n", mram, id[0], id[1], id[2], okay ? "PASS" : "FAIL");
        PVDX_ASSERT_MSG(okay, "MRAM hardware ID\n");
        if (!okay) {
            all_okay = false;
            continue;
        }

        uint8_t initial_status = read_status(mram);
        okay = disable_block_protection(mram) == MRAM_INIT_OK && set_persistent_mode(mram) == MRAM_INIT_OK;
        info("MRAM HW chip %u status=%02x NV8=%02x V8=%02x init=%s\n", mram, initial_status, read_nonvol_reg(mram, PMM_REG),
             read_vol_reg(mram, PMM_REG), okay ? "PASS" : "FAIL");
        PVDX_ASSERT_MSG(okay, "MRAM hardware initialization\n");
        saved[mram - 1] = okay && read_bytes(mram, MRAM_HW_TEST_ADDRESS, original[mram - 1], MRAM_HW_TEST_SIZE) &&
            read_bytes(mram, MRAM_HW_TEST_ADDRESS, actual, MRAM_HW_TEST_SIZE) && mram_test_compare(mram, actual, original[mram - 1]);
        PVDX_ASSERT_MSG(saved[mram - 1], "MRAM stable original snapshot\n");
        if (!saved[mram - 1]) {
            all_okay = false;
            continue;
        }

        // Exercise the two BP bits omitted by the old 0x0C mask, then verify their removal.
        for (unsigned int bit = 0; bit < 2; bit++) {
            uint8_t protected_status = (initial_status & 0xA0u) | (bit == 0 ? 0x10u : 0x40u);
            bool protection_okay = write_status(mram, protected_status) && (read_status(mram) & 0xFCu) == protected_status &&
                disable_block_protection(mram) == MRAM_INIT_OK && (read_status(mram) & 0xFCu) == (initial_status & 0xA0u);
            info("MRAM HW chip %u BP=%02x set/clear/preserve: %s\n", mram, bit == 0 ? 0x10 : 0x40, protection_okay ? "PASS" : "FAIL");
            PVDX_ASSERT_MSG(protection_okay, "MRAM hardware protection regression\n");
            okay = okay && protection_okay;
        }
        // Always try to leave the device writable, including after a failed protection test.
        okay = (disable_block_protection(mram) == MRAM_INIT_OK) && okay;

        for (unsigned int pattern = 0; pattern < 5 && okay; pattern++) {
            uint32_t random_state = 0xA53C9671u ^ (mram * 17u) ^ (pattern * 0x17171717u);
            for (unsigned int i = 0; i < MRAM_HW_TEST_SIZE; i++) {
                random_state ^= random_state << 13u;
                random_state ^= random_state >> 17u;
                random_state ^= random_state << 5u;
                expected[i] = pattern == 0 ? (uint8_t)((i * 37u) ^ (mram * 13u))
                    : pattern == 1         ? 0x00u
                    : pattern == 2         ? 0xFFu
                                           : (uint8_t)random_state;
            }
            bool pattern_okay = write_bytes(mram, MRAM_HW_TEST_ADDRESS, expected, MRAM_HW_TEST_SIZE) &&
                read_bytes(mram, MRAM_HW_TEST_ADDRESS, actual, MRAM_HW_TEST_SIZE) && mram_test_compare(mram, actual, expected);
            info("MRAM HW chip %u pattern %u (512 bytes, cross-page): %s\n", mram, pattern, pattern_okay ? "PASS" : "FAIL");
            PVDX_ASSERT_MSG(pattern_okay, "MRAM hardware pattern readback\n");
            okay = okay && pattern_okay;
        }
        all_okay = all_okay && okay;
        delay_ms(200);
    }

    if (all_okay) {
        for (unsigned int i = 0; i < MRAM_HW_TEST_SIZE; i++) {
            expected[i] = (uint8_t)((i * 19u) ^ 0xA5u);
        }
        mram_write_bytes(MRAM_HW_TEST_ADDRESS, expected, MRAM_HW_TEST_SIZE);
        for (uint8_t mram = 1; mram <= 3; mram++) {
            bool replica_okay =
                read_bytes(mram, MRAM_HW_TEST_ADDRESS, actual, MRAM_HW_TEST_SIZE) && mram_test_compare(mram, actual, expected);
            PVDX_ASSERT_MSG(replica_okay, "MRAM hardware public write replica\n");
            all_okay = all_okay && replica_okay;
        }
        // Inject a different flipped bit in each replica: bitwise majority must recover the original.
        for (uint8_t mram = 1; mram <= 3; mram++) {
            uint8_t corrupted = expected[0] ^ (1u << (mram - 1));
            bool injected = write_bytes(mram, MRAM_HW_TEST_ADDRESS, &corrupted, 1);
            PVDX_ASSERT_MSG(injected, "MRAM hardware majority fault injection\n");
            all_okay = all_okay && injected;
        }
        memset(actual, 0, sizeof(actual));
        bool replicas_differ = false;
        bool majority_okay = !mram_read_bytes(MRAM_HW_TEST_ADDRESS, actual, MRAM_HW_TEST_SIZE, &replicas_differ) && replicas_differ &&
            mram_test_compare(0, actual, expected);
        PVDX_ASSERT_MSG(majority_okay, "MRAM hardware majority read (and replica disagreement reported)\n");
        all_okay = all_okay && majority_okay;
        // The read no longer writes back; the caller scrubs with the verified data.
        bool scrubbed = !mram_write_bytes(MRAM_HW_TEST_ADDRESS, actual, MRAM_HW_TEST_SIZE);
        PVDX_ASSERT_MSG(scrubbed, "MRAM hardware scrub write\n");
        all_okay = all_okay && scrubbed;
        for (uint8_t mram = 1; mram <= 3; mram++) {
            bool repaired = read_bytes(mram, MRAM_HW_TEST_ADDRESS, actual, MRAM_HW_TEST_SIZE) && mram_test_compare(mram, actual, expected);
            info("MRAM HW chip %u public write / majority scrub: %s\n", mram, repaired ? "PASS" : "FAIL");
            PVDX_ASSERT_MSG(repaired, "MRAM hardware replica repair\n");
            all_okay = all_okay && repaired;
        }
    }

    for (uint8_t mram = 1; mram <= 3; mram++) {
        if (!saved[mram - 1]) {
            continue;
        }
        bool restored = disable_block_protection(mram) == MRAM_INIT_OK &&
            write_bytes(mram, MRAM_HW_TEST_ADDRESS, original[mram - 1], MRAM_HW_TEST_SIZE) &&
            read_bytes(mram, MRAM_HW_TEST_ADDRESS, actual, MRAM_HW_TEST_SIZE) && mram_test_compare(mram, actual, original[mram - 1]);
        for (unsigned int repeat = 0; restored && repeat < 2; repeat++) {
            restored =
                read_bytes(mram, MRAM_HW_TEST_ADDRESS, actual, MRAM_HW_TEST_SIZE) && mram_test_compare(mram, actual, original[mram - 1]);
        }
        info("MRAM HW chip %u original 512-byte restoration: %s\n", mram, restored ? "PASS" : "FAIL");
        PVDX_ASSERT_MSG(restored, "MRAM hardware restoration\n");
        all_okay = all_okay && restored;
        delay_ms(200);
    }
    info("MRAM HW END: %s\n", all_okay ? "PASS" : "FAIL");
}
#endif

// ---------------------- CRC-32 ----------------------

static uint32_t crc32_table[256];

uint32_t crc32(const uint8_t *block, uint32_t size) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t crc = i;
        for (int j = 0; j < 8; j++) {
            uint32_t xor_val;
            if (crc & 1) {
                xor_val = 0xEDB88320;
            } else
                xor_val = 0;
            crc = (crc >> 1) ^ xor_val;
        }
        crc32_table[i] = crc;
    }

    uint32_t crc = 0xFFFFFFFF;
    for (uint32_t i = 0; i < size; i++) {
        crc = (crc >> 8) ^ crc32_table[(crc ^ block[i]) & 0xFF];
    }
    return crc ^ 0xFFFFFFFF;
}