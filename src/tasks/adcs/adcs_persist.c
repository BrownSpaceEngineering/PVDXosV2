/**
 * adcs_persist.c
 *
 * Saves the ADCS state that can't be recovered from the sensors (the TLE, UTC, and the ground-set sensor maps and
 * magnetorquer configuration) to MRAM, as records in the ADCS
 * region (see mram_map.h), each checked by a CRC and kept on all three chips. Attitude and filter state aren't saved:
 * they go stale within seconds, and the filter re-initializes from detumbling.
 *
 * Created: October 30, 2026
 * Authors: Zach Mahan
 */

#include "tasks/adcs/adcs_persist.h"

#include "drivers/mram/mram_map.h"
#include "logging.h"
#include "tasks/adcs/adcs_task.h"

// Offsets of the records in the ADCS MRAM region
#define ADCS_TLE_RECORD_OFFSET 0x000u
#define ADCS_UTC_RECORD_OFFSET 0x100u
#define ADCS_CONFIG_RECORD_OFFSET 0x200u

_Static_assert(MRAM_RECORD_OVERHEAD + sizeof(adcs_tle_t) <= ADCS_UTC_RECORD_OFFSET, "the TLE record runs into the UTC record");
_Static_assert(ADCS_UTC_RECORD_OFFSET + MRAM_RECORD_OVERHEAD + sizeof(uint32_t) <= ADCS_CONFIG_RECORD_OFFSET,
               "the UTC record runs into the config record");
_Static_assert(ADCS_CONFIG_RECORD_OFFSET + MRAM_RECORD_OVERHEAD + sizeof(adcs_config_t) <= MRAM_ADCS_SIZE,
               "ADCS records must fit their MRAM region");

/* ---------- PUBLIC FUNCTIONS ---------- */

#if defined(NO_MRAM)
// A NO_MRAM build has no MRAM: nothing is saved, and nothing is restored on boot

void adcs_persist_save_tle(const adcs_tle_t *const tle) {
    (void)tle;
}

bool adcs_persist_load_tle(adcs_tle_t *const tle) {
    (void)tle;
    return false;
}

bool adcs_persist_save_utc(const uint32_t unix_time) {
    (void)unix_time;
    return true; // nothing to save, so nothing to retry
}

bool adcs_persist_load_utc(uint32_t *const unix_time) {
    (void)unix_time;
    return false;
}

bool adcs_persist_save_config(const adcs_config_t *const config) {
    (void)config;
    return true; // nothing to save, so nothing to retry
}

bool adcs_persist_load_config(adcs_config_t *const config) {
    (void)config;
    return false;
}

#else

// A plant sim build (make PLANT_SIM=1) runs on a simulated orbit and clock, which must not replace the real saved state
    #ifdef PLANT_SIM
        #define ADCS_PERSIST_SKIP_IN_PLANT_SIM(ret)                                                                                        \
            do {                                                                                                                           \
                debug("adcs persist: skipped in plant sim build\n");                                                                       \
                return ret;                                                                                                                \
            } while (0)
    #else
        #define ADCS_PERSIST_SKIP_IN_PLANT_SIM(ret)
    #endif

void adcs_persist_save_tle(const adcs_tle_t *const tle) {
    ADCS_PERSIST_SKIP_IN_PLANT_SIM();
    (void)mram_record_save(MRAM_REGION_ADCS, ADCS_TLE_RECORD_OFFSET, tle, sizeof(*tle));
}

bool adcs_persist_load_tle(adcs_tle_t *const tle) {
    ADCS_PERSIST_SKIP_IN_PLANT_SIM(false);
    return mram_record_load(MRAM_REGION_ADCS, ADCS_TLE_RECORD_OFFSET, tle, sizeof(*tle));
}

bool adcs_persist_save_utc(const uint32_t unix_time) {
    // Skipping counts as saved: the plant sim must not keep retrying a save it never wants to make
    ADCS_PERSIST_SKIP_IN_PLANT_SIM(true);
    return mram_record_save(MRAM_REGION_ADCS, ADCS_UTC_RECORD_OFFSET, &unix_time, sizeof(unix_time));
}

bool adcs_persist_load_utc(uint32_t *const unix_time) {
    ADCS_PERSIST_SKIP_IN_PLANT_SIM(false);
    return mram_record_load(MRAM_REGION_ADCS, ADCS_UTC_RECORD_OFFSET, unix_time, sizeof(*unix_time));
}

bool adcs_persist_save_config(const adcs_config_t *const config) {
    ADCS_PERSIST_SKIP_IN_PLANT_SIM(true);
    return mram_record_save(MRAM_REGION_ADCS, ADCS_CONFIG_RECORD_OFFSET, config, sizeof(*config));
}

bool adcs_persist_load_config(adcs_config_t *const config) {
    ADCS_PERSIST_SKIP_IN_PLANT_SIM(false);
    return mram_record_load(MRAM_REGION_ADCS, ADCS_CONFIG_RECORD_OFFSET, config, sizeof(*config));
}

#endif // NO_MRAM
