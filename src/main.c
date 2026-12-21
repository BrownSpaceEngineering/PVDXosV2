/**
 * main.c
 *
 * The main entry point for PVDXos. This file initializes the hardware and MRAM, and runs the antenna burn sequence
 * (deploy wait, charge wait, firings, its progress kept in MRAM) only in a build armed with BURN_SEQUENCE_FIRE_BURN_WIRE.
 * It then logs what the bootloader did, runs the startup device checks (and a BURN_SEQUENCE build's UHF step), creates
 * the OS integrity tasks and the Cosmic Monkey task, and starts the FreeRTOS scheduler. A WIPE_BURN_RECORD build
 * instead clears the burn record from MRAM right after MRAM init, and idles there.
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
#include "arducam_driver.h"
#include "boot_record.h"
#include "burn/burn_uhf.h"
#include "ccsds/ccsds.h"
#include "checks/device_checks.h"
#include "cosmic_monkey_task.h"
#include "display_driver.h"
#include "drivers/fuel_gauge/fuel_gauge_driver.h"
#include "drivers/rtc/rtc_driver.h"
#include "globals.h" // defines BURN_SEQUENCE
#include "image_buffer_PVDX.h"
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

#define BURN_WAIT_MINUTES 30
// How long the burn wire is on, by the lowest pack's charge just before it fires. The wire runs straight off the packs'
// unregulated voltage, so it heats faster on a fuller pack (P = V^2 / R): ground tests burned through within 5 s on a
// pack at least half charged. A low pack gets longer, and a fuller one shorter, so the unregulated draw is only long
// when it has to be. The charge wait below means a burn normally starts at 50% or more.
// TODO(blocked on power team): the power team proposed these and asked for a second opinion
#define BURN_ON_SECONDS_BELOW_20_PCT 30
#define BURN_ON_SECONDS_BELOW_50_PCT 20
#define BURN_ON_SECONDS_ABOVE_50_PCT 10
#define BURN_ON_SECONDS_NO_PACK_READ 30 // no fuel gauge answered: the longest
// The burn wire fires BURN_FIRINGS times, BURN_RETRY_PAUSE_S apart. Nothing senses whether the antenna deployed, so the
// later firings are retries in case an earlier one didn't burn through, and they always run.
#define BURN_FIRINGS 3u
#define BURN_RETRY_PAUSE_S 60u
#define POST_BURN_STEP_MINUTES 2 // wait before each post-burn step

#define CAMERA_CAPTURE_ATTEMPTS 3
cosmic_monkey_task_arguments_t cm_args = {0};

// How often the burn wait saves its progress to MRAM, so a reboot resumes the wait instead of restarting it
#define BURN_RECORD_SAVE_PERIOD_S 60u
// How often a WIPE_BURN_RECORD build repeats its result, so that an RTT log opened late still shows it
#define WIPE_REPORT_PERIOD_S 60u

// After BURN_WAIT_MINUTES, the burn also waits for the lowest battery pack to reach BURN_MIN_SOC_PCT, so that it never
// draws from a drained pack. It waits at most BURN_MAX_CHARGE_WAIT_MINUTES, the whole of it if no fuel gauge answers,
// and then burns anyway, since never deploying would end the mission.
// TODO(blocked on power team): the charge the burn needs, and the longest the packs could take to reach it
#define BURN_MIN_SOC_PCT 50.0f
#define BURN_MAX_CHARGE_WAIT_MINUTES (24u * 60u)
// A boot that ends after a firing starts but before the burn is recorded may have browned out under the burn wire's
// draw, so the next boot waits for BURN_MIN_SOC_PCT again before firing, even once the wait above has run out. This wait
// is shorter: by then the packs have already had a day to charge. Four hours spans at least two sunlit passes (about
// 95 min orbits) wherever in the orbit the reboot lands, and at most two of these waits run (one before each retry), so
// the burn is delayed by at most 8 hours more.
#define BURN_RETRY_MAX_CHARGE_WAIT_MINUTES (4u * 60u)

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

// Waits one second at a time.
// The watchdog task never runs either, so the hardware watchdog is normally off. It is fed every second anyway in
// case it is still running from an earlier boot.
[[maybe_unused]] static void wait_seconds_feeding_watchdog(uint32_t seconds) {
    for (uint32_t s = 0; s < seconds; s++) {
        watchdog_pet();
        os_delay_ms(1000);
    }
}

[[maybe_unused]] static void wait_minutes_before(uint32_t minutes, const char *next_step) {
    info("Waiting %lu minutes before %s\n", (unsigned long)minutes, next_step);
    for (uint32_t minute = 0; minute < minutes; minute++) {
        wait_seconds_feeding_watchdog(60);
        info("%lu/%lu minutes elapsed\n", (unsigned long)(minute + 1), (unsigned long)minutes);
    }
}

/* ---------- STEP 2: OLED ---------- */

[[maybe_unused]] static void show_logo_on_display(void) {
    if (init_display_hardware() != SUCCESS) {
        warning("display: init failed, skipping OLED\n");
        return;
    }
    display_set_buffer(IMAGE_BUFFER_PVDX);
    if (display_update() != SUCCESS) {
        warning("display: update failed\n");
        return;
    }
    info("display: showing PVDX logo\n");
}

/* ---------- STEP 3: CAMERA PICTURE OVER RTT ---------- */

// Called before the device checks, so that the camera check can capture too (BURN_SEQUENCE_CAMERA_CHECK_CAPTURE)
[[maybe_unused]] static void configure_camera_rtt_channel(void) {
#if defined(RELEASE)
    // No host drains channel 2 in flight, so drop image bytes that don't fit rather than hang
    const unsigned rtt_image_mode = SEGGER_RTT_MODE_NO_BLOCK_SKIP;
#else
    // Block so image bytes are not dropped. NOTE: this hangs until a host reads RTT channel 2
    const unsigned rtt_image_mode = SEGGER_RTT_MODE_BLOCK_IF_FIFO_FULL;
#endif
    SEGGER_RTT_ConfigUpBuffer(CAMERA_RTT_OUTPUT_CHANNEL, "Image", camera_rtt_image_buffer, SEGGER_RTT_IMAGE_BUFFER_SIZE, rtt_image_mode);
}

[[maybe_unused]] static void send_picture_over_rtt(void) {
    for (uint32_t attempt = 1; attempt <= CAMERA_CAPTURE_ATTEMPTS; attempt++) {
        watchdog_pet();
        status_t status = init_arducam_hardware(ARDUCAM_DEFAULT_RESOLUTION);
        if (status == SUCCESS) {
            status = capture_rtt();
        }
        if (status == SUCCESS) {
            info("camera: picture sent over RTT channel %d\n", CAMERA_RTT_OUTPUT_CHANNEL);
            arducam_sleep();
            return;
        }
        warning("camera: attempt %lu/%d failed (status=%d)\n", (unsigned long)attempt, CAMERA_CAPTURE_ATTEMPTS, status);
    }
    warning("camera: giving up on the picture\n");
    arducam_sleep();
}

/* ---------- BURN WIRE STATE IN MRAM ---------- */

// Persists across reboots, as an MRAM record at the start of its own region (see mram_map.h)
typedef struct {
    uint32_t boot_count;          // boots seen since the record was created
    uint32_t burned;              // nonzero once the burn wire has been fired
    uint32_t burn_attempts;       // firings started: incremented just before each, so a reboot mid-burn is visible
    uint32_t elapsed_wait_s;      // seconds of the pre-burn wait completed so far
    uint32_t charge_wait_s;       // seconds spent after that waiting for the packs to charge
    uint32_t retry_charge_wait_s; // seconds of the recharge wait before the next firing, after a boot ended mid-firing
} burn_record_t;

// Reads the record from the first MRAM module holding a valid copy. A missing record is replaced by a fresh one,
// which means the full wait runs again: waiting too long is safer than burning too early.
static burn_record_t load_burn_record(void) {
    burn_record_t record;
#ifdef NO_MRAM
    // A NO_MRAM build keeps the record only in RAM, so every boot starts a fresh one
    record = (burn_record_t){0};
#else
    if (!mram_record_load(MRAM_REGION_BURN_RECORD, 0, &record, sizeof(record))) {
        warning_impl("[!] No valid burn record in MRAM; starting a fresh one\n");
        record = (burn_record_t){0};
    }
#endif
    return record;
}

// Writes the record to all three MRAM modules
static void save_burn_record(const burn_record_t *const p_record) {
#ifdef NO_MRAM
    (void)p_record;
#else
    if (!mram_record_save(MRAM_REGION_BURN_RECORD, 0, p_record, sizeof(*p_record))) {
        warning_impl("[!] Could not write the burn record to every MRAM chip\n");
    }
#endif
}

// Reads every battery pack and gives the lowest state of charge among those that read. False if none read.
[[maybe_unused]] static bool read_lowest_pack_soc(float *const p_soc_pct) {
    fg_reading_t packs[FG_NUM_PACKS];
    (void)fg_read_all(packs); // warns about each pack that fails
    bool any_valid = false;
    for (uint8_t ch = 0; ch < FG_NUM_PACKS; ch++) {
        if (packs[ch].valid && (!any_valid || packs[ch].soc_pct < *p_soc_pct)) {
            *p_soc_pct = packs[ch].soc_pct;
            any_valid = true;
        }
    }
    return any_valid;
}

// How long to fire the burn wire for, from the lowest pack's charge now (BURN_ON_SECONDS_*)
[[maybe_unused]] static uint32_t burn_on_seconds(void) {
    float soc_pct = 0.0f;
    if (!read_lowest_pack_soc(&soc_pct)) {
        warning_impl("[!] No battery pack read before the burn; burning for the longest time\n");
        return BURN_ON_SECONDS_NO_PACK_READ;
    }
    const uint32_t seconds = soc_pct < 20.0f   ? BURN_ON_SECONDS_BELOW_20_PCT
                             : soc_pct < 50.0f ? BURN_ON_SECONDS_BELOW_50_PCT
                                               : BURN_ON_SECONDS_ABOVE_50_PCT;
    info_impl("[+] Lowest battery pack at %ld m%%: burn for %lu s\n", (long)(soc_pct * 1000.0f), (unsigned long)seconds);
    return seconds;
}

// Waits until the lowest battery pack reaches BURN_MIN_SOC_PCT, or until *p_wait_s reaches max_wait_minutes (all of
// it if no fuel gauge answers). *p_wait_s is a field of the record, saved every BURN_RECORD_SAVE_PERIOD_S so that a
// reboot resumes the wait instead of restarting it.
[[maybe_unused]] static void wait_for_charge(burn_record_t *const p_record, uint32_t *const p_wait_s, uint32_t max_wait_minutes,
                                             const char *name) {
    while (true) {
        float soc_pct = 0.0f;
        const bool soc_read = read_lowest_pack_soc(&soc_pct);
        if (soc_read && soc_pct >= BURN_MIN_SOC_PCT) {
            info_impl("[+] Lowest battery pack at %ld m%%: charged enough to burn\n", (long)(soc_pct * 1000.0f));
            return;
        }
        if (*p_wait_s >= max_wait_minutes * 60u) {
            warning_impl("[!] %s: battery packs not charged to %ld%% after %lu minutes; burning anyway\n", name, (long)BURN_MIN_SOC_PCT,
                         (unsigned long)max_wait_minutes);
            return;
        }
        if (soc_read) {
            info("%s: lowest pack at %ld m%%, %lu/%lu s\n", name, (long)(soc_pct * 1000.0f), (unsigned long)*p_wait_s,
                 (unsigned long)(max_wait_minutes * 60u));
        } else {
            warning("%s: no battery pack read, %lu/%lu s\n", name, (unsigned long)*p_wait_s, (unsigned long)(max_wait_minutes * 60u));
        }
        wait_seconds_feeding_watchdog(BURN_RECORD_SAVE_PERIOD_S);
        *p_wait_s += BURN_RECORD_SAVE_PERIOD_S;
        save_burn_record(p_record);
    }
}

#ifdef WIPE_BURN_RECORD
    #ifdef NO_MRAM
        #error "WIPE_BURN_RECORD wipes MRAM, so it can't be built with NO_MRAM"
    #endif

// The pre-flight wipe: zeroes the burn record's whole MRAM region (the reflash record with it) on every chip, so that
// the flight build starts from a fresh record. Runs nothing else and never returns.
__attribute__((noreturn)) static void wipe_burn_record_region(void) {
    const mram_status_t erased = mram_region_erase(MRAM_REGION_BURN_RECORD);
    while (true) {
        uint8_t chips_erased = 0;
        for (uint8_t mram = 1; mram <= MRAM_CHIP_COUNT; mram++) {
            if (get_mram_state(erased, mram) == MRAM_STATE_OK) {
                info_impl("[+] Wipe: MRAM%u burn record region zeroed and read back as zeros\n", mram);
                chips_erased++;
            } else {
                warning_impl("[!] Wipe: MRAM%u NOT wiped (chip failed, or write or read-back failed); it may still hold a record\n", mram);
            }
        }
        if (chips_erased == MRAM_CHIP_COUNT) {
            info_impl("[+] Wipe: burn record wiped on all %u MRAM chips; flash the flight build next\n", MRAM_CHIP_COUNT);
        } else {
            // mram_record_load() copies a valid record from any one chip back to the others, so one unwiped chip is enough
            warning_impl("[!] Wipe: INCOMPLETE, %u of %u MRAM chips wiped; do not fly until all are\n", chips_erased, MRAM_CHIP_COUNT);
        }
        wait_seconds_feeding_watchdog(WIPE_REPORT_PERIOD_S);
    }
}
#endif

/* ---------- REFLASH RECORD IN MRAM ---------- */

// Kept after the burn record, in its region: both are main.c's boot bookkeeping
#define REFLASH_RECORD_OFFSET 0x100u

// Boots on which the bootloader repaired flash from the MRAM golden copy
typedef struct {
    uint32_t count;
    uint32_t timestamps[8]; // newest first: the last UTC the ADCS task saved before that reflash's reset, 0 if none
} reflash_record_t;

_Static_assert(MRAM_RECORD_OVERHEAD + sizeof(burn_record_t) <= REFLASH_RECORD_OFFSET, "the burn record runs into the reflash record");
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

    // BURN SEQUENCE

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

#ifdef WIPE_BURN_RECORD
    wipe_burn_record_region(); // never returns
#endif

    burn_record_t burn_record = load_burn_record();
    burn_record.boot_count++;
    save_burn_record(&burn_record);
    // Called outside info(): in RELEASE builds info() compiles out, but this should always be printed
    info_impl("[+] Boot %lu; burn wire %s (%lu attempts), %lu s of the burn wait, %lu s of the charge wait and %lu s of the retry "
              "charge wait done\n",
              (unsigned long)burn_record.boot_count, burn_record.burned ? "burned" : "not burned", (unsigned long)burn_record.burn_attempts,
              (unsigned long)burn_record.elapsed_wait_s, (unsigned long)burn_record.charge_wait_s,
              (unsigned long)burn_record.retry_charge_wait_s);

// BEFORE-FLIGHT: define macro
#ifdef BURN_SEQUENCE_FIRE_BURN_WIRE
    if (!burn_record.burned) {
        // Wait out the rest of BURN_WAIT_MINUTES, saving progress every BURN_RECORD_SAVE_PERIOD_S so that a reboot
        // resumes the wait instead of restarting it. BURN_WAIT_MINUTES * 60 must be a multiple of the save period.
        while (burn_record.elapsed_wait_s < BURN_WAIT_MINUTES * 60u) {
            wait_seconds_feeding_watchdog(BURN_RECORD_SAVE_PERIOD_S);
            burn_record.elapsed_wait_s += BURN_RECORD_SAVE_PERIOD_S;
            save_burn_record(&burn_record);
            info("Burn wait: %lu/%lu s\n", (unsigned long)burn_record.elapsed_wait_s, (unsigned long)(BURN_WAIT_MINUTES * 60u));
        }

        // Then wait for the packs to charge, saving progress like the wait above
        if (init_fuel_gauges() != SUCCESS) {
            warning_impl("[!] Not every fuel gauge answered; the burn goes by the packs that read\n");
        }
        wait_for_charge(&burn_record, &burn_record.charge_wait_s, BURN_MAX_CHARGE_WAIT_MINUTES, "Charge wait");

        // Firings started but the burn not recorded: the last boot ended mid-firing (or in a pause between firings),
        // maybe a brown-out. Let the packs recharge before the next firing, even if the charge wait has run out.
        if (burn_record.burn_attempts > 0 && burn_record.burn_attempts < BURN_FIRINGS) {
            warning_impl("[!] The last boot ended after firing %lu of %u started; recharging before the next\n",
                         (unsigned long)burn_record.burn_attempts, BURN_FIRINGS);
            wait_for_charge(&burn_record, &burn_record.retry_charge_wait_s, BURN_RETRY_MAX_CHARGE_WAIT_MINUTES, "Retry charge wait");
        }

        // Fire BURN_FIRINGS times. burn_attempts counts the firings started, so a reboot partway carries on with the
        // next one (the interrupted one counts), and a firing that browns the board out can't repeat forever.
        while (burn_record.burn_attempts < BURN_FIRINGS) {
            if (burn_record.burn_attempts > 0) {
                info_impl("[+] Next burn in %lu s\n", (unsigned long)BURN_RETRY_PAUSE_S);
                wait_seconds_feeding_watchdog(BURN_RETRY_PAUSE_S);
            }
            const uint32_t on_s = burn_on_seconds();

            // Recorded before burning, so that a reboot mid-burn shows up as an attempt. A reboot during this firing
            // gets a fresh retry charge wait.
            burn_record.burn_attempts++;
            burn_record.retry_charge_wait_s = 0;
            save_burn_record(&burn_record);

            // stuff commented out for utmost safety

            // BEFORE-FLIGHT: uncomment and test
            // gpio_set_pin_level(BURN, true);

            info_impl("[+] Burn pin (PB29) on for %lu s (firing %lu of %u)\n", (unsigned long)on_s,
                      (unsigned long)burn_record.burn_attempts, BURN_FIRINGS);
            wait_seconds_feeding_watchdog(on_s);

            // BEFORE-FLIGHT: uncomment and test
            // gpio_set_pin_level(BURN, false);

            info_impl("[+] Burn pin (PB29) off\n");
        }

        // Whatever happened: nothing senses deployment, and the OS must start
        burn_record.burned = 1;
        save_burn_record(&burn_record);
        info_impl("[+] Burn recorded in MRAM\n");
    }
#else
    // A bench build: no waits, no firing, and only boot_count written, so a flight build still finds the waits undone
    info_impl("[+] Burn sequence not armed (BURN_SEQUENCE_FIRE_BURN_WIRE undefined): skipped, burn record left as it was\n");
#endif

    spi_m_sync_enable(&SPI_MAGNETOMETER_GYRO);

    // Start the RTC (and the UHF radio's timestamp counter it is calibrated against) before any task reads the time.
    // The UHF radio task calibrates it from then on, since it owns the radio's SPI bus
    if (init_rtc_hardware() != SUCCESS) {
        warning("rtc: Hardware initialization failed\n");
    }

    log_boot_record();

    // Before the tests, which exercise the USLP transmit path and its mutex
    ccsds_init();

/* -------------------------------------- TESTS ---------------------------------------------- */
#ifdef UNITTEST
    tests_run();
#endif

    /* ---------- DEVICE CHECKS ---------- */

    configure_camera_rtt_channel();

    bool at_least_one_failed = check_all_devices_on_startup();
    info("AT_LEAST_ONE_DEVICE_FAILED: %d\n", at_least_one_failed);
    (void)at_least_one_failed; // unused when info() compiles out

    /* ---------- POST-BURN STEPS, TWO MINUTES APART ---------- */

#if BURN_SEQUENCE_UHF_MODE == BURN_UHF_MODE_LINK
    wait_minutes_before(POST_BURN_STEP_MINUTES, "the UHF tx/rx link");
    burn_uhf_link();
#elif BURN_SEQUENCE_UHF_MODE == BURN_UHF_MODE_BEACON
    wait_minutes_before(POST_BURN_STEP_MINUTES, "UHF beacons");
    burn_uhf_beacon();
#endif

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
    #if defined(DEVBUILD)  // set to 0 for now for ease of debugging
    cm_args.frequency = 0; // Bitflips per second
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
    vTaskStartScheduler();
    fatal("vTaskStartScheduler Returned! -- Should never happen!\n");
}

// Thin wrapper so debuggers can break on pvdx_main without matching every bootloader's main().
int main(void) {
    pvdx_main();
    return 0;
}
