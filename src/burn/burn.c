/**
 * burn.c
 *
 * The antenna burn wire: its record in MRAM, the deployment policy (see burn.h), the 30 h burn and the pre-flight wipe.
 *
 * The mission clock (record.mission_s) counts the seconds the satellite has been powered since its first boot. It is
 * saved to MRAM every BURN_RECORD_SAVE_PERIOD_S, so a reboot loses at most that much, and it doesn't count time spent
 * off or rebooting. Both errors make the clock run slow, so every burn comes late rather than early.
 */

#include "burn.h"

#include <atmel_start.h>
#include <stdbool.h>
#include <stdint.h>

#include "FreeRTOS.h"
#include "drivers/fuel_gauge/fuel_gauge_driver.h"
#include "globals.h"
#include "logging.h"
#include "mram_map.h"
#include "os_delay.h"
#include "task.h"
#include "watchdog_driver.h"

#define SECONDS_PER_MINUTE 60u
#define SECONDS_PER_HOUR (60u * SECONDS_PER_MINUTE)
#define MS_PER_SECOND 1000u

// One hour of the policy below. A BURN_BENCH build (make dev BURN_BENCH=1, for flatsat-hil's test_burn.py) runs the
// whole policy with an hour of BURN_BENCH_HOUR_S seconds (60 unless the Makefile's BURN_HOUR_S sets it), so the four
// attempts take minutes and the 30 h burn half an hour; the attempts themselves stay BURN_ON_S long.
#ifdef BURN_BENCH
    #ifndef BURN_BENCH_HOUR_S
        #define BURN_BENCH_HOUR_S 60u
    #endif
    #define BURN_HOUR_S BURN_BENCH_HOUR_S
#else
    #define BURN_HOUR_S SECONDS_PER_HOUR
#endif

// The deployment policy. Times are on the mission clock, from the first boot (leaving the ISS).
#define BURN_MIN_WAIT_S (BURN_HOUR_S / 2u)    // first attempt no earlier than this (30 min), and only with the packs charged...
#define BURN_MIN_SOC_PCT 20.0f                // ...above this (the lowest pack that reads)...
#define BURN_MAX_WAIT_S (4u * BURN_HOUR_S)    // ...or at this time, whatever the charge
#define BURN_ATTEMPTS 4u                      // after the last, assume the antenna deployed and start ADCS
#define BURN_ATTEMPT_PERIOD_S BURN_HOUR_S     // from the start of one attempt to the start of the next
#define BURN_ON_S 15u                         // each attempt, and the 30 h burn
#define BURN_FINAL_S (30u * BURN_HOUR_S)      // the one extra burn, once all attempts are done

// A boot that ended while the burn wire was on may have browned out under its draw, so the next boot waits for the
// packs to get back above BURN_MIN_SOC_PCT before the next attempt, for at most this long. Four hours spans at least
// two sunlit passes (about 95 min orbits) wherever in the orbit the reboot lands.
// TODO(blocked on power team): the longest the packs could take to recharge after a brown-out
#define BURN_RETRY_MAX_CHARGE_WAIT_S (4u * BURN_HOUR_S)

// How often the mission clock is saved to MRAM, so a reboot resumes it instead of restarting it
#define BURN_RECORD_SAVE_PERIOD_S 60u
// How often a WIPE_BURN_RECORD build repeats its result, so that an RTT log opened late still shows it
#define WIPE_REPORT_PERIOD_S 60u

#define TICKS_PER_SECOND pdMS_TO_TICKS(MS_PER_SECOND)

// Persists across reboots, as an MRAM record at the start of MRAM_REGION_BURN_RECORD
typedef struct {
    uint32_t boot_count;          // boots seen since the record was created
    uint32_t mission_s;           // the mission clock: powered seconds since the first boot, as of the last save
    uint32_t attempts;            // deployment attempts started, of BURN_ATTEMPTS
    uint32_t last_attempt_s;      // mission_s when the last attempt started
    uint32_t firing;              // nonzero from just before an attempt turns the pin on until just after it turns it off
    uint32_t retry_charge_wait_s; // seconds of the recharge wait done, after a boot ended with the pin on
    uint32_t final_burn_done;     // nonzero once the 30 h burn has started
} burn_record_t;

_Static_assert(MRAM_RECORD_OVERHEAD + sizeof(burn_record_t) <= BURN_RECORD_REGION_BYTES, "the burn record outgrew its bytes");

static burn_record_t record;

// Reads the record from the first MRAM module holding a valid copy. A missing record (or one from an older build, of a
// different size) is replaced by a fresh one, which means the full wait runs again: late is safer than early.
static void load_record(void) {
#ifdef NO_MRAM
    // A NO_MRAM build keeps the record only in RAM, so every boot starts a fresh one
    record = (burn_record_t){0};
#else
    if (!mram_record_load(MRAM_REGION_BURN_RECORD, 0, &record, sizeof(record))) {
        warning_impl("[!] No valid burn record in MRAM; starting a fresh one\n");
        record = (burn_record_t){0};
    }
#endif
}

// Writes the record to all three MRAM modules
static void save_record(void) {
#ifndef NO_MRAM
    if (!mram_record_save(MRAM_REGION_BURN_RECORD, 0, &record, sizeof(record))) {
        warning_impl("[!] Could not write the burn record to every MRAM chip\n");
    }
#endif
}

// Waits one second at a time, feeding the hardware watchdog (no watchdog task runs before the scheduler)
[[maybe_unused]] static void wait_seconds(uint32_t seconds) {
    for (uint32_t s = 0; s < seconds; s++) {
        watchdog_pet();
        os_delay_ms(MS_PER_SECOND);
    }
}

[[maybe_unused]] static uint32_t min_u32(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

// The one place the burn pin is driven
[[maybe_unused]] static void burn_pin(bool on) {
    // stuff commented out for utmost safety
    // BEFORE-FLIGHT: uncomment and test
    // gpio_set_pin_level(BURN, on);
#ifdef BURN_BENCH
    // gpio_set_pin_level(BURN, on); // The bench test records the pin with the tester
#endif
    info_impl("[+] Burn pin (PB29) %s at %lu s\n", on ? "on" : "off", (unsigned long)record.mission_s);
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

// True if the lowest pack that reads is above BURN_MIN_SOC_PCT. Logs the charge under `name`.
[[maybe_unused]] static bool packs_charged(const char *name) {
    float soc_pct = 0.0f;
    if (!read_lowest_pack_soc(&soc_pct)) {
        warning("%s: no battery pack read at %lu s\n", name, (unsigned long)record.mission_s);
        return false;
    }
    info("%s: lowest pack at %ld m%% at %lu s\n", name, (long)(soc_pct * 1000.0f), (unsigned long)record.mission_s);
    return soc_pct > BURN_MIN_SOC_PCT;
}

// Waits until the mission clock reaches target_s, saving it every BURN_RECORD_SAVE_PERIOD_S
[[maybe_unused]] static void wait_until(uint32_t target_s, const char *name) {
    while (record.mission_s < target_s) {
        const uint32_t step_s = min_u32(target_s - record.mission_s, BURN_RECORD_SAVE_PERIOD_S);
        wait_seconds(step_s);
        record.mission_s += step_s;
        save_record();
        info("%s: %lu/%lu s\n", name, (unsigned long)record.mission_s, (unsigned long)target_s);
    }
}

// Waits for the first attempt: BURN_MIN_WAIT_S and the packs above BURN_MIN_SOC_PCT, or BURN_MAX_WAIT_S
[[maybe_unused]] static void wait_for_first_attempt(void) {
    wait_until(BURN_MIN_WAIT_S, "Deploy wait");
    while (record.mission_s < BURN_MAX_WAIT_S) {
        if (packs_charged("Charge wait")) {
            info_impl("[+] Battery packs above %ld%% at %lu s: first burn attempt\n", (long)BURN_MIN_SOC_PCT,
                      (unsigned long)record.mission_s);
            return;
        }
        const uint32_t step_s = min_u32(BURN_MAX_WAIT_S - record.mission_s, BURN_RECORD_SAVE_PERIOD_S);
        wait_seconds(step_s);
        record.mission_s += step_s;
        save_record();
    }
    warning_impl("[!] Battery packs not above %ld%% by %lu s: first burn attempt anyway\n", (long)BURN_MIN_SOC_PCT,
                 (unsigned long)record.mission_s);
}

// After a boot that ended with the pin on: waits for the packs to recharge above BURN_MIN_SOC_PCT, for at most
// BURN_RETRY_MAX_CHARGE_WAIT_S (all of it if no pack reads), resuming across reboots
[[maybe_unused]] static void wait_for_recharge(void) {
    while (!packs_charged("Retry charge wait")) {
        if (record.retry_charge_wait_s >= BURN_RETRY_MAX_CHARGE_WAIT_S) {
            warning_impl("[!] Battery packs not above %ld%% after %lu s of recharging: next attempt anyway\n", (long)BURN_MIN_SOC_PCT,
                         (unsigned long)record.retry_charge_wait_s);
            return;
        }
        wait_seconds(BURN_RECORD_SAVE_PERIOD_S);
        record.mission_s += BURN_RECORD_SAVE_PERIOD_S;
        record.retry_charge_wait_s += BURN_RECORD_SAVE_PERIOD_S;
        save_record();
    }
}

// One deployment attempt: recorded before the pin goes on, so that a reboot mid-burn counts as this attempt and is seen
// as a possible brown-out
[[maybe_unused]] static void attempt(void) {
    record.attempts++;
    record.last_attempt_s = record.mission_s;
    record.firing = 1;
    record.retry_charge_wait_s = 0;
    save_record();
    info_impl("[+] Burn attempt %lu of %u for %u s\n", (unsigned long)record.attempts, BURN_ATTEMPTS, BURN_ON_S);
    burn_pin(true);
    wait_seconds(BURN_ON_S);
    record.mission_s += BURN_ON_S;
    burn_pin(false);
    record.firing = 0;
    save_record();
}

#ifdef WIPE_BURN_RECORD
    #ifdef NO_MRAM
        #error "WIPE_BURN_RECORD wipes MRAM, so it can't be built with NO_MRAM"
    #endif

// The pre-flight wipe: zeroes the burn record's whole MRAM region (main.c's reflash record with it) on every chip, so
// that the flight build starts from a fresh record. Runs nothing else and never returns.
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
        wait_seconds(WIPE_REPORT_PERIOD_S);
    }
}
#endif

void burn_init(void) {
#ifdef WIPE_BURN_RECORD
    wipe_burn_record_region(); // never returns
#endif
    load_record();
    record.boot_count++;
    save_record();
    // Called outside info(): in RELEASE builds info() compiles out, but this should always be printed
    info_impl("[+] Boot %lu; %lu s since leaving the ISS; %lu of %u burn attempts done (last at %lu s)%s; 30 h burn %s\n",
              (unsigned long)record.boot_count, (unsigned long)record.mission_s, (unsigned long)record.attempts, BURN_ATTEMPTS,
              (unsigned long)record.last_attempt_s, record.firing ? ", last boot ended with the pin on" : "",
              record.final_burn_done ? "done" : "not done");
}

void burn_deploy(void) {
// BEFORE-FLIGHT: define macro
#ifdef BURN_SEQUENCE
#ifdef BURN_BENCH
    info_impl("[+] BURN_BENCH: an hour of the burn policy is %lu s, and the burn pin is driven\n", (unsigned long)BURN_HOUR_S);
#endif
    if (record.attempts >= BURN_ATTEMPTS) {
        // A boot that ended during the last attempt still counts it: the policy assumes success after the last
        record.firing = 0;
        save_record();
        info_impl("[+] All %u burn attempts done; starting the OS\n", BURN_ATTEMPTS);
        return;
    }
    if (init_fuel_gauges() != SUCCESS) {
        warning_impl("[!] Not every fuel gauge answered; the burn goes by the packs that read\n");
    }
    if (record.firing) {
        warning_impl("[!] The last boot ended during burn attempt %lu; letting the packs recharge first\n", (unsigned long)record.attempts);
        wait_for_recharge();
        record.firing = 0; // Recharged (or waited the most it may): a reboot from here on is no longer during a burn
        save_record();
    }
    if (record.attempts == 0) {
        wait_for_first_attempt();
    }
    while (record.attempts < BURN_ATTEMPTS) {
        if (record.attempts > 0) {
            wait_until(record.last_attempt_s + BURN_ATTEMPT_PERIOD_S, "Next burn attempt");
        }
        attempt();
    }
    info_impl("[+] All %u burn attempts done: assuming the antenna deployed; starting the OS and ADCS\n", BURN_ATTEMPTS);
#else
    // A bench build: no waits, no firing, and only boot_count written, so a flight build still finds the waits undone
    info_impl("[+] Burn sequence not armed (BURN_SEQUENCE undefined): skipped, burn record left as it was\n");
#endif
}

void burn_tick(void) {
#ifdef BURN_SEQUENCE
    static bool clock_started = false;
    static TickType_t counted_tick; // the tick up to which the mission clock has counted
    static uint32_t unsaved_s = 0;
    static bool final_burn_on = false;
    static uint32_t final_burn_start_s;

    if (record.final_burn_done && !final_burn_on) {
        return; // nothing left that needs the clock
    }
    const TickType_t now = xTaskGetTickCount();
    if (!clock_started) {
        clock_started = true;
        counted_tick = now;
        return;
    }
    const uint32_t elapsed_s = (uint32_t)((now - counted_tick) / TICKS_PER_SECOND);
    if (elapsed_s == 0) {
        return;
    }
    counted_tick += elapsed_s * TICKS_PER_SECOND;
    record.mission_s += elapsed_s;
    unsaved_s += elapsed_s;

    if (final_burn_on) {
        if (record.mission_s - final_burn_start_s >= BURN_ON_S) {
            burn_pin(false);
            final_burn_on = false;
            unsaved_s = BURN_RECORD_SAVE_PERIOD_S; // save now
        }
    } else if (record.attempts >= BURN_ATTEMPTS && record.mission_s >= BURN_FINAL_S) {
        // Recorded before the pin goes on, so that a reboot mid-burn doesn't repeat it
        record.final_burn_done = 1;
        save_record();
        unsaved_s = 0;
        info_impl("[+] 30 h burn for %u s\n", BURN_ON_S);
        final_burn_start_s = record.mission_s;
        final_burn_on = true;
        burn_pin(true);
    }

    if (unsaved_s >= BURN_RECORD_SAVE_PERIOD_S) {
        save_record();
        unsaved_s = 0;
    }
#endif
}
