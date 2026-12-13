#ifndef ADCS_PERSIST_H
#define ADCS_PERSIST_H

// Includes
#include <stdbool.h>
#include <stdint.h>

#include "globals.h"

/**
 * \fn adcs_persist_save_tle
 *
 * \brief Saves a TLE to MRAM
 *
 * \param tle the TLE to save
 */
void adcs_persist_save_tle(const adcs_tle_t *const tle);

/**
 * \fn adcs_persist_load_tle
 *
 * \brief Loads the last saved TLE from MRAM
 *
 * \param tle the TLE to fill
 *
 * \returns bool, whether a saved TLE was found and passed its integrity check
 */
bool adcs_persist_load_tle(adcs_tle_t *const tle);

/**
 * \fn adcs_persist_save_utc
 *
 * \brief Saves the current UTC to MRAM
 *
 * \param unix_time the current UTC, as seconds since the Unix epoch
 *
 * \returns bool, whether it was saved. false if MRAM refused the write (it does in STATE_LOW_POWER_IDLE, see
 * region_address() in mram_map.c) or any chip's write failed (see mram_record_save()), so the caller can try again
 */
bool adcs_persist_save_utc(const uint32_t unix_time);

/**
 * \fn adcs_persist_load_utc
 *
 * \brief Loads the last saved UTC from MRAM
 *
 * \param unix_time the UTC to fill, as seconds since the Unix epoch
 *
 * \returns bool, whether a saved UTC was found and passed its integrity check
 */
bool adcs_persist_load_utc(uint32_t *const unix_time);

// The sensor maps and magnetorquer configuration set from the ground (SET_ADCS_CONFIG), re-applied after every reboot:
// body_reset() goes back to the as-built values. Codes and bits as in tel_adcs_data_t (mag_map, gyro_map, coil_config).
typedef struct {
    int8_t mag_map[3];
    int8_t gyro_map[3];
    uint8_t coil_config; // TEL_ADCS_COIL_* bits
} adcs_config_t;

/**
 * \fn adcs_persist_save_config
 *
 * \brief Saves the ground-set sensor maps and magnetorquer configuration to MRAM
 *
 * \param config the configuration to save
 *
 * \returns bool, whether it was saved (false as for adcs_persist_save_utc(), so the caller can try again)
 */
bool adcs_persist_save_config(const adcs_config_t *const config);

/**
 * \fn adcs_persist_load_config
 *
 * \brief Loads the last saved ground-set configuration from MRAM
 *
 * \param config the configuration to fill
 *
 * \returns bool, whether one was found and passed its integrity check (false: use the as-built configuration)
 */
bool adcs_persist_load_config(adcs_config_t *const config);

#endif // ADCS_PERSIST_H
