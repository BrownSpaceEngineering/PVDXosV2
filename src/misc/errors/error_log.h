#ifndef ERROR_LOG_H
#define ERROR_LOG_H

#include <stdint.h>

/*
 * The most recently seen warning and fatal call sites, with counts, for telemetry. Kept in backup RAM, so it survives
 * resets (a fatal's included) but not power loss.
 *
 * Each call site has a 32-bit code:
 *   bit  31     level (ERROR_LEVEL_*)
 *   bits 30-24  detail: the status_t that caused it, or 0
 *   bits 23-16  file ID (scripts/file_ids.py numbers src/'s .c files; ERROR_FILE_ID_UNKNOWN outside them)
 *   bits 15-0   line
 * and each entry a time of its last occurrence:
 *   bits 31-29  boots ago (0 = this boot, saturating at ERROR_BOOTS_AGO_MAX)
 *   bits 28-0   seconds since that boot started
 * Code 0 is an empty entry. scripts/decode_os_error.py turns codes back into file:line.
 */

#define ERROR_LOG_LENGTH 4

#define ERROR_LEVEL_WARNING 0u
#define ERROR_LEVEL_FATAL 1u
#define ERROR_FILE_ID_UNKNOWN 0xFFu

#define ERROR_BOOTS_AGO_SHIFT 29
#define ERROR_BOOTS_AGO_MAX 7u
#define ERROR_SECONDS_MASK ((1u << ERROR_BOOTS_AGO_SHIFT) - 1)

// Defined per file by src/build_rules.mk
#ifndef __FILE_ID__
    #define __FILE_ID__ ERROR_FILE_ID_UNKNOWN
#endif

// The code of an error at this line
#define ERROR_CODE(level, detail)                                                                                                          \
    (((uint32_t)(level) << 31) | (((uint32_t)(detail) & 0x7Fu) << 24) | ((uint32_t)(__FILE_ID__) << 16) | ((uint32_t)__LINE__ & 0xFFFFu))

typedef struct {
    uint32_t codes[ERROR_LOG_LENGTH];  // most recently seen first
    uint32_t times[ERROR_LOG_LENGTH];  // last occurrence: boots ago, seconds since that boot
    uint16_t counts[ERROR_LOG_LENGTH]; // occurrences in that boot, saturating
    uint32_t total;                    // errors since the log was cleared, saturating
} error_log_t;

/**
 * Keeps the log a reset left behind, one boot older, or clears it if backup RAM doesn't hold one (after power loss).
 * Call once, first thing at boot
 */
void error_log_init(void);

/**
 * Empties the log and zeroes its total
 */
void error_log_clear(void);

/**
 * Records an error. A code already seen this boot is counted and moved to the front; a new one takes the slot of the
 * least recently seen warning, or of the least recently seen fatal if every entry is a fatal. Safe from any context:
 * tasks, interrupts, before the scheduler starts
 *
 * \param code - ERROR_CODE() of the error
 */
void error_log_record(uint32_t code);

/**
 * Copies the log out
 *
 * \param out - where to copy it
 */
void error_log_snapshot(error_log_t *out);

#endif // ERROR_LOG_H
