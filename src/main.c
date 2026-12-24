/**
 * main.c
 *
 * The main entry point for PVDXos. This file initializes the hardware and MRAM, runs the antenna burn sequence
 * (src/burn/burn.c), logs what the bootloader did, runs the startup device checks, creates the OS integrity tasks and
 * the Cosmic Monkey task, and starts the FreeRTOS scheduler.
 *
 * Created: November 20, 2023
 * Modified: December 17, 2026
 * Authors: Oren Kohavi, Siddharta Laloux, Tanish Makadia, Yi Liu,
 *          Defne Doken, Aidan Wang, Ignacio Blancas Rodriguez, Alexander Thaep
 */

#include "main.h"

#include <string.h>

#include "../bootloader/src/image_format.h"
#include "SEGGER_RTT.h"
#include "arducam_driver.h" // camera-focus branch: focus_loop()
#include "boot_record.h"
#include "burn/burn.h"
#include "ccsds/ccsds.h"
#include "checks/device_checks.h"
#include "cosmic_monkey_task.h"
#include "display_driver.h" // RST_LOW()
#include "drivers/rtc/rtc_driver.h"
#include "globals.h"
#include "logging.h"
#include "mram_map.h"
#include "mutexes.h"
#include "os_delay.h"
#include "rtos_start.h"
#include "task_list.h"
#include "tasks/adcs/adcs_persist.h"
#include "tasks/task_manager/task_manager_task.h"
#include "telemetry/telemetry.h"
#include "tests/test.h"
#include "watchdog_driver.h"
#include "watchdog_task.h"

cosmic_monkey_task_arguments_t cm_args = {0};

__attribute__((unused)) static const char *mram_state_name(uint8_t state) { // Unused when logging compiles out
    static const char *const names[] = {"off", "ok", "degraded", "failed"};
    return names[state & 0x03u];
}

static status_t PVDX_init(void) {
    // The RTT control block is pinned to the start of RAM and shared with stage 2, so it is not zeroed at startup:
    // re-create it before anything logs (otherwise RTT would keep using stage 2's buffer pointers).
    SEGGER_RTT_Init();
    // Segger Buffer 0 is pre-configured at compile time according to segger documentation
    // Config the logging output channel (assuming it's not zero)
    if (LOGGING_RTT_OUTPUT_CHANNEL != 0) {
        SEGGER_RTT_ConfigUpBuffer(LOGGING_RTT_OUTPUT_CHANNEL, "Log Output", SEGGER_RTT_LOG_BUFFER, SEGGER_RTT_LOG_BUFFER_SIZE,
                                  SEGGER_RTT_MODE_NO_BLOCK_SKIP);
    }
    return SUCCESS;
}

/* ---------- REFLASH RECORD IN MRAM ---------- */

// Kept after the burn record (burn.c), in its region: both are boot bookkeeping
#define REFLASH_RECORD_OFFSET BURN_RECORD_REGION_BYTES

// Boots on which the bootloader repaired flash from the MRAM golden copy
typedef struct {
    uint32_t count;
    uint32_t timestamps[8]; // newest first: the last UTC the ADCS task saved before that reflash's reset, 0 if none
} reflash_record_t;

_Static_assert(REFLASH_RECORD_OFFSET + MRAM_RECORD_OVERHEAD + sizeof(reflash_record_t) <= MRAM_BURN_RECORD_SIZE,
               "the reflash record must fit its MRAM region");

// Loads the reflash record, adds this boot to it if the bootloader repaired flash, and puts it in telemetry. A NO_MRAM
// build keeps nothing, so it always reports 0 reflashes
static void record_reflash(bool reflashed) {
    reflash_record_t record = {0};
#ifdef NO_MRAM
    (void)reflashed;
#else
    if (!mram_record_load(MRAM_REGION_BURN_RECORD, REFLASH_RECORD_OFFSET, &record, sizeof(record))) {
        record = (reflash_record_t){0};
    }
    if (reflashed) {
        // UTC isn't restored until the ADCS task starts, so the time is the last one it saved (at most a minute before
        // the reset, unless the satellite was off)
        uint32_t last_saved_utc = 0;
        memmove(&record.timestamps[1], &record.timestamps[0], sizeof(record.timestamps) - sizeof(record.timestamps[0]));
        record.timestamps[0] = adcs_persist_load_utc(&last_saved_utc) ? last_saved_utc : 0;
        record.count++;
        if (!mram_record_save(MRAM_REGION_BURN_RECORD, REFLASH_RECORD_OFFSET, &record, sizeof(record))) {
            warning_impl("[!] Could not write the reflash record to every MRAM chip\n");
        }
        info_impl("[+] Reflash %lu recorded\n", (unsigned long)record.count);
    }
#endif
    telemetry_update_reflashes(record.count, record.timestamps);
}

// Logs what stage 1 and stage 2 did this boot (bootloader/src/boot_record.h), records any flash repair in MRAM (see
// record_reflash()), then invalidates the record.
static void log_boot_record(void) {
    volatile boot_record_t *record = (volatile boot_record_t *)BOOT_RECORD_ADDR;
    if (record->magic != BOOT_RECORD_MAGIC) {
        warning("Boot: no boot record from stage 1/2 (magic %x)\n", (unsigned int)record->magic);
        record_reflash(false);
        return;
    }
    telemetry_update_boot_data(&(tel_boot_data_t){
        .stage2_slot = record->stage2_slot,
        .repair = record->repair,
        .blocks_flagged = record->blocks_flagged,
        .blocks_unfixed = record->blocks_unfixed,
    });

    if (record->stage2_slot == BOOT_STAGE2_SLOT_FALLBACK) {
        warning("Boot: all stage-2 copies failed their CRC; stage 1 started the OS directly (no MRAM repair)\n");
    } else if (record->stage2_slot == BOOT_STAGE2_SLOT_UNKNOWN) {
        info("Boot: stage 2 entered without stage 1\n");
    } else {
        info("Boot: stage 2 copy %u\n", (unsigned int)record->stage2_slot);
    }

    // Why the chip last reset (RSTC.RCAUSE, kept across the bootloader's jumps): a brownout or a watchdog expiry leaves no
    // log line of its own, so this is the only trace of one
    const uint8_t rcause = hri_rstc_read_RCAUSE_reg(RSTC);
    info("Boot: reset cause 0x%02x%s%s%s%s%s%s%s%s\n", (unsigned int)rcause, (rcause & RSTC_RCAUSE_POR) ? " power-on" : "",
         (rcause & RSTC_RCAUSE_BODCORE) ? " brownout-core" : "", (rcause & RSTC_RCAUSE_BODVDD) ? " brownout-VDD" : "",
         (rcause & RSTC_RCAUSE_NVM) ? " NVM" : "", (rcause & RSTC_RCAUSE_EXT) ? " external" : "",
         (rcause & RSTC_RCAUSE_WDT) ? " watchdog" : "", (rcause & RSTC_RCAUSE_SYST) ? " system" : "",
         (rcause & RSTC_RCAUSE_BACKUP) ? " backup" : "");
    (void)rcause; // unused when info() compiles out
    logging_report_last_fatal();

    if (record->stage2_slot != BOOT_STAGE2_SLOT_FALLBACK) {
        info("Boot: MRAM modules at init %s/%s/%s, at handoff %s/%s/%s\n", mram_state_name(record->mram_status_init),
             mram_state_name(record->mram_status_init >> 2), mram_state_name(record->mram_status_init >> 4),
             mram_state_name(record->mram_status_final), mram_state_name(record->mram_status_final >> 2),
             mram_state_name(record->mram_status_final >> 4));

        switch (record->refresh) {
            case BOOT_REFRESH_NOT_REQUESTED:
                break;
            case BOOT_REFRESH_OK:
                info("Boot: MRAM refresh complete (%u blocks copied)\n", (unsigned int)record->refresh_blocks);
                break;
            case BOOT_REFRESH_NO_MRAM:
                warning("Boot: MRAM refresh requested but no MRAM module is healthy; will retry next boot\n");
                break;
            case BOOT_REFRESH_BAD_FLASH:
                warning("Boot: MRAM refresh refused: flash image fails its own header/CRCs at %x; will retry next boot\n",
                        (unsigned int)record->refresh_fail_addr);
                break;
            case BOOT_REFRESH_MODULE_LOST:
                warning(
                    "Boot: MRAM refresh incomplete: fewer than 2 MRAM modules healthy, or one dropped out (%u blocks "
                    "copied); will retry next boot\n",
                    (unsigned int)record->refresh_blocks);
                break;
            default:
                warning("Boot: MRAM refresh FAILED at MRAM %x after %u blocks; golden copy invalid, will retry next boot\n",
                        (unsigned int)record->refresh_fail_addr, (unsigned int)record->refresh_blocks);
                break;
        }

        switch (record->repair) {
            case BOOT_REPAIR_DONE:
                info(
                    "Boot: flash checked against MRAM: %u blocks, %u repaired, %u with unusable MRAM copy, %u program "
                    "failures%s\n",
                    (unsigned int)record->blocks_checked, (unsigned int)record->blocks_repaired, (unsigned int)record->blocks_bad_mram,
                    (unsigned int)record->blocks_program_failed,
                    record->header_row == BOOT_HEADER_ROW_REWRITTEN ? ", header row rewritten" : "");
                if (record->header_row == BOOT_HEADER_ROW_FAILED) {
                    warning("Boot: flash header row differed from MRAM and reprogramming it FAILED\n");
                }
                if (record->mram_scrubs != 0u) {
                    warning("Boot: MRAM replicas disagreed on %u reads; the verified data was written back to every module\n",
                            (unsigned int)record->mram_scrubs);
                }
                if (record->blocks_flagged != 0u) {
                    // Bit n = app block n; printed as two 32-bit halves (high, low).
                    info("Boot: flash blocks flagged %08x%08x\n", (unsigned int)(record->blocks_flagged >> 32),
                         (unsigned int)record->blocks_flagged);
                }
                if (record->blocks_unfixed != 0u) {
                    warning("Boot: flash blocks still WRONG at OS start %08x%08x\n", (unsigned int)(record->blocks_unfixed >> 32),
                            (unsigned int)record->blocks_unfixed);
                }
                if (record->blocks_ecc_scrubbed != 0u || record->blocks_ecc_dual != 0u || record->ecc_last_err != 0u) {
                    warning("Boot: flash ECC: %u blocks scrubbed (single-bit), %u with dual-bit errors, last ECCERR %x\n",
                            (unsigned int)record->blocks_ecc_scrubbed, (unsigned int)record->blocks_ecc_dual,
                            (unsigned int)record->ecc_last_err);
                }
                break;
            case BOOT_REPAIR_NO_MRAM:
                warning("Boot: flash repair skipped: no healthy MRAM module\n");
                break;
            case BOOT_REPAIR_HEADER_READ_FAILED:
                warning("Boot: flash repair skipped: MRAM header read failed\n");
                break;
            case BOOT_REPAIR_DISABLED:
                warning("Boot: stage 2 built with NO_MRAM: flash not checked against MRAM\n");
                break;
            case BOOT_REPAIR_NO_IMAGE:
                warning("Boot: flash repair skipped: MRAM holds no valid golden image\n");
                break;
            case BOOT_REPAIR_NVM_TIMEOUT:
                warning("Boot: flash repair stopped: the NVM controller stopped responding, and stage 2 did not reset\n");
                break;
            case BOOT_REPAIR_SKIPPED_NVM_TIMEOUT:
                warning(
                    "Boot: flash repair skipped: the NVM controller stopped responding during the last two boots' repairs "
                    "(stage 2 reset after each); next boot repairs again\n");
                break;
            default:
                warning("Boot: stage 2 did not record a repair result\n");
                break;
        }
    }
    record_reflash(record->stage2_slot != BOOT_STAGE2_SLOT_FALLBACK && record->repair == BOOT_REPAIR_DONE && record->blocks_repaired != 0u);
    record->magic = 0u;
}

/* ---------- CAMERA FOCUS LOOP (bench branch camera-focus: not for flight) ---------- */

// Shows a checkerboard on the display and streams a photo of it over RTT every FOCUS_PERIOD_MS, forever, for focusing
// the camera on the display: scripts/focus_view.py saves the photos and scores their sharpness. It runs instead of the
// device checks and the scheduler, so no task starts and nothing transmits.
#define FOCUS_PERIOD_MS 2000u // Start to start; an 800x600 photo takes about 1.2 s to read and send
#define FOCUS_SQUARE_PX 8u    // Even, so both pixels of a byte fall in the same square
#define FOCUS_CYCLES_PER_MS (CONF_CPU_FREQUENCY / 1000u)

static color_t focus_checkerboard[DISPLAY_BUFFER_SIZE];

static void focus_loop(void) {
    for (uint32_t y = 0; y < SSD1362_HEIGHT; y++) {
        for (uint32_t x = 0; x < SSD1362_WIDTH; x += 2) {
            const bool lit = ((x / FOCUS_SQUARE_PX) + (y / FOCUS_SQUARE_PX)) % 2u == 0u;
            focus_checkerboard[y * (SSD1362_WIDTH / 2) + x / 2] = lit ? 0xFF : 0x00;
        }
    }
    watchdog_feed(WDT);
    if (init_display_hardware() == SUCCESS) {
        display_set_buffer(focus_checkerboard);
        if (display_update() == SUCCESS) {
            info("focus: checkerboard on the display (%u px squares)\n", FOCUS_SQUARE_PX);
        } else {
            warning("focus: drawing the checkerboard failed\n");
        }
    } else {
        warning("focus: display init failed\n");
    }

    if (SEGGER_RTT_ConfigUpBuffer(CAMERA_RTT_OUTPUT_CHANNEL, "Image", camera_rtt_image_buffer, sizeof(camera_rtt_image_buffer),
                                  SEGGER_RTT_MODE_NO_BLOCK_SKIP) < 0) {
        warning("focus: couldn't configure the RTT image channel\n");
    }
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk; // The cycle counter times the period (init_rtc_hardware() also does)
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    bool camera_ready = false;
    for (uint32_t photo = 1;; photo++) {
        const uint32_t start = DWT->CYCCNT;
        watchdog_feed(WDT);
        if (!camera_ready) {
            camera_ready = init_arducam_hardware(ARDUCAM_DEFAULT_RESOLUTION) == SUCCESS; // Includes a 1 s exposure settle
            if (!camera_ready) {
                warning("focus: camera init failed, retrying\n");
            }
            watchdog_feed(WDT);
        }
        if (camera_ready) {
            const status_t result = capture_rtt();
            info("focus: photo %lu %s\n", (unsigned long)photo, result == SUCCESS ? "sent" : "failed");
            camera_ready = result == SUCCESS; // A failed capture inits the camera again
        }
        const uint32_t elapsed_ms = (DWT->CYCCNT - start) / FOCUS_CYCLES_PER_MS;
        if (elapsed_ms < FOCUS_PERIOD_MS) {
            os_delay_ms(FOCUS_PERIOD_MS - elapsed_ms);
        }
    }
}

void pvdx_main(void) {
    /* ---------- HARDWARE & LOGGING INITIALIZATION + BOOTLOADER CHECK ---------- */

    /* Initializes MCU, drivers and middleware */
    atmel_start_init();
    // Stage 2 turns the watchdog on, but if every stage-2 copy failed its CRC, stage 1 started us with it still off
    if (ensure_watchdog_enabled()) {
        warning("Boot: hardware watchdog was off (stage 2 didn't run); turned it on with a 16 s period\n");
    }
    // Turn all LEDs off: they light when high, and Atmel Start drives every LED pin high
    gpio_set_pin_level(LED_ORANGE1, false);
    gpio_set_pin_level(LED_ORANGE2, false);
    gpio_set_pin_level(LED_RED, false);
    // Hold the OLED in reset so a warm reboot blanks it; Atmel Start drives DISPLAY_RST high.
    // OPERATION_DISPLAY_INIT (init_display_hardware) pulses RST to bring it back.
    RST_LOW();
    PVDX_init();
    // info_impl(RTT_CTRL_RESET RTT_CTRL_CLEAR); // Reset the terminal
    info("--- Atmel & Hardware Initialization Complete ---\n");
    info("[+] Build Type: %s\n", BUILD_TYPE);
    info("[+] Build Date: %s\n", BUILD_DATE);
    info("[+] Build Time: %s\n", BUILD_TIME);
    info("[+] Built from branch: %s\n", GIT_BRANCH_NAME);
    info("[+] Built from commit: %s\n", GIT_COMMIT_HASH);

    // Initialize the mutex for the I2C bus shared by Arducam, fuel gauges, and PMB before the burn sequence (which
    // reads the fuel gauges) and the startup checks/tests
    i2c_sensors_bus_mutex = xSemaphoreCreateMutexStatic(&i2c_sensors_bus_mutex_buffer);

    if (i2c_sensors_bus_mutex == NULL) {
        fatal("Failed to create I2C_SENSORS bus mutex\n");
    }
    // atmel_start_init() initializes the shared buses but leaves them disabled; the drivers on them assume they are
    // enabled
    if (i2c_m_sync_enable(&I2C_SENSORS) != 0) {
        warning("Failed to enable the I2C_SENSORS bus\n");
    }

#ifdef NO_MRAM
    warning_impl("[!] NO_MRAM build: MRAM is never touched, and nothing persists across reboots\n");
#else
    // The only mram_map_init() call; everything else uses mram_map_status()
    mram_status_t mram_status = mram_map_init();
    for (uint8_t mram = 1; mram <= MRAM_CHIP_COUNT; mram++) {
        if (get_mram_state(mram_status, mram) != MRAM_STATE_OK) {
            warning_impl("[!] MRAM%u failed to initialize; the burn record relies on the other modules\n", mram);
        }
    }
#endif

    // The burn record and, in a WIPE_BURN_RECORD build, the wipe (never returns); then the burn attempts, if not all done
    burn_init();
    burn_deploy();

    spi_m_sync_enable(&SPI_MAGNETOMETER_GYRO);

    // Start the RTC (and the UHF radio's timestamp counter it is calibrated against) before any task reads the time.
    // The UHF radio task calibrates it from then on, since it owns the radio's SPI bus
    if (init_rtc_hardware() != SUCCESS) {
        warning("rtc: Hardware initialization failed\n");
    }

    log_boot_record();

    focus_loop(); // camera-focus branch: never returns

    // Before the tests, which exercise the USLP transmit path and its mutex
    ccsds_init();

/* -------------------------------------- TESTS ---------------------------------------------- */
#ifdef UNITTEST
    tests_run();
#endif

    /* ---------- DEVICE CHECKS ---------- */

    bool at_least_one_failed = check_all_devices_on_startup();
    info("AT_LEAST_ONE_DEVICE_FAILED: %d\n", at_least_one_failed);
    (void)at_least_one_failed; // unused when info() compiles out

    // Initialize a mutex wrapping the shared PVDX task list struct
    task_list_mutex = xSemaphoreCreateMutexStatic(&task_list_mutex_buffer);

    if (task_list_mutex == NULL) {
        fatal("Failed to create PVDX task list mutex\n");
    }

    init_adc1_mutex();

    if (task_list[0] != p_watchdog_task) {
        fatal("Watchdog is not first in task_list!\n");
    }

    // Initialize all OS integrity tasks
    for (pvdx_task_t **curr_task = task_list; *curr_task != NULL; curr_task++) {
        if ((*curr_task)->task_type == OS) {
            init_task_pointer(*curr_task);
            info("%s initialized\n", (*curr_task)->name);
        }
    }

    /* ---------- COSMIC MONKEY TASK ---------- */

#if defined(UNITTEST) || defined(DEVBUILD)
    #if defined(UNITTEST)
    cm_args.frequency = 1;
    #endif
    #if defined(DEVBUILD)
        #ifndef COSMIC_MONKEY_HZ // make dev COSMIC_MONKEY_HZ=<n> turns it on, for the soak's RAM bit flip runs
            #define COSMIC_MONKEY_HZ 0
        #endif
    cm_args.frequency = COSMIC_MONKEY_HZ; // Bit flips per second
    #endif

    TaskHandle_t cosmic_monkey_task_handle =
        xTaskCreateStatic(main_cosmic_monkey, "CosmicMonkey", COSMIC_MONKEY_TASK_STACK_SIZE, (void *)&cm_args, 1,
                          cosmic_monkey_mem.cosmic_monkey_task_stack, &cosmic_monkey_mem.cosmic_monkey_task_tcb);
    if (cosmic_monkey_task_handle == NULL) {
        warning("Cosmic Monkey Task Creation Failed!\n");
    } else {
        info("Cosmic Monkey Task initialized\n");
    }
#endif // Cosmic Monkey

    /* ---------- START FREERTOS SCHEDULER ---------- */

    // Start the scheduler
    logging_scheduler_starting();
    vTaskStartScheduler();
    fatal("vTaskStartScheduler Returned! -- Should never happen!\n");
}

// Thin wrapper so debuggers can break on pvdx_main without matching every bootloader's main().
int main(void) {
    pvdx_main();
    return 0;
}
