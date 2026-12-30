#include "error_log.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "FreeRTOS.h"
#include "sam.h"
#include "task.h"

#define ERROR_LOG_MAGIC 0x4552524Cu // "ERRL"

// Backup RAM isn't zeroed at startup, so the magic and checksum tell a sealed log from what power loss leaves behind
typedef struct {
    uint32_t magic;
    error_log_t log;
    uint32_t checksum;
} stored_log_t;

static stored_log_t stored __attribute__((section(".bkupram")));

// Masks every interrupt, returning the previous mask for unmask()
static uint32_t mask(void) {
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    return primask;
}

static void unmask(uint32_t primask) {
    __set_PRIMASK(primask);
}

// FNV-1a
static uint32_t checksum(const error_log_t *log) {
    const uint8_t *bytes = (const uint8_t *)log;
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < sizeof(*log); i++) {
        hash = (hash ^ bytes[i]) * 16777619u;
    }
    return hash;
}

static void seal(void) {
    stored.magic = ERROR_LOG_MAGIC;
    stored.checksum = checksum(&stored.log);
}

static bool is_sealed(void) {
    return stored.magic == ERROR_LOG_MAGIC && stored.checksum == checksum(&stored.log);
}

static bool is_fatal(uint32_t code) {
    return code >> 31 == ERROR_LEVEL_FATAL;
}

static uint32_t boots_ago(uint32_t time) {
    return time >> ERROR_BOOTS_AGO_SHIFT;
}

static uint32_t make_time(uint32_t boots, uint32_t seconds) {
    return (boots << ERROR_BOOTS_AGO_SHIFT) | (seconds & ERROR_SECONDS_MASK);
}

// Seconds since the tick started, counting tick overflows. Call with interrupts masked: FreeRTOS reads them unguarded
static uint32_t uptime_seconds(void) {
    TimeOut_t now;
    vTaskInternalSetTimeOutState(&now);
    const uint64_t ticks = ((uint64_t)(uint32_t)now.xOverflowCount << 32) | now.xTimeOnEntering;
    return (uint32_t)(ticks / configTICK_RATE_HZ);
}

// The entry counting code this boot, or ERROR_LOG_LENGTH if there's none
static size_t find_this_boot(const error_log_t *log, uint32_t code) {
    for (size_t i = 0; i < ERROR_LOG_LENGTH; i++) {
        if (log->codes[i] == code && boots_ago(log->times[i]) == 0) {
            return i;
        }
    }
    return ERROR_LOG_LENGTH;
}

// The entry a new code replaces: the least recently seen warning (empty entries count as warnings), else the last fatal
static size_t find_replaceable(const error_log_t *log) {
    for (size_t i = ERROR_LOG_LENGTH; i > 0; i--) {
        if (!is_fatal(log->codes[i - 1])) {
            return i - 1;
        }
    }
    return ERROR_LOG_LENGTH - 1;
}

static void move_to_front(error_log_t *log, size_t slot) {
    const uint32_t code = log->codes[slot];
    const uint32_t time = log->times[slot];
    const uint16_t count = log->counts[slot];
    for (size_t i = slot; i > 0; i--) {
        log->codes[i] = log->codes[i - 1];
        log->times[i] = log->times[i - 1];
        log->counts[i] = log->counts[i - 1];
    }
    log->codes[0] = code;
    log->times[0] = time;
    log->counts[0] = count;
}

void error_log_init(void) {
    if (!is_sealed()) {
        error_log_clear();
        return;
    }
    const uint32_t primask = mask();
    error_log_t *log = &stored.log;
    for (size_t i = 0; i < ERROR_LOG_LENGTH; i++) {
        const uint32_t boots = boots_ago(log->times[i]);
        if (log->codes[i] != 0 && boots < ERROR_BOOTS_AGO_MAX) {
            log->times[i] = make_time(boots + 1, log->times[i]);
        }
    }
    seal();
    unmask(primask);
}

void error_log_clear(void) {
    const uint32_t primask = mask();
    memset(&stored.log, 0, sizeof(stored.log));
    seal();
    unmask(primask);
}

void error_log_record(uint32_t code) {
    const uint32_t primask = mask();
    error_log_t *log = &stored.log;
    size_t slot = find_this_boot(log, code);
    if (slot == ERROR_LOG_LENGTH) {
        slot = find_replaceable(log);
        log->codes[slot] = code;
        log->counts[slot] = 0;
    }
    if (log->counts[slot] < UINT16_MAX) {
        log->counts[slot]++;
    }
    log->times[slot] = make_time(0, uptime_seconds());
    move_to_front(log, slot);
    if (log->total < UINT32_MAX) {
        log->total++;
    }
    seal();
    unmask(primask);
}

void error_log_snapshot(error_log_t *out) {
    const uint32_t primask = mask();
    *out = stored.log;
    unmask(primask);
}
