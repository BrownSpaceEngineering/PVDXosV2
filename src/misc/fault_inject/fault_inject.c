/**
 * fault_inject.c
 *
 * Driver fault injection for dev and test builds (see fault_inject.h). Compiled into every build so that the header's
 * #error catches a fault flag in a build without DEVBUILD; without a flag it compiles to nothing.
 *
 * Created: December 27, 2026
 * Authors: PVDX
 */

#include "fault_inject.h"

#ifdef FAULT_INJECT

#include <string.h>

#include "atmel_start.h" // RAND_0, the TRNG
#include "logging.h"
#include "os_delay.h"

#define FAULT_DELAY_MAX_MS 100u

static const char *const kind_names[] = {
    [FAULT_NONE] = "none", [FAULT_FAIL] = "fail",   [FAULT_FLIP] = "flip", [FAULT_STUCK] = "stuck", [FAULT_ZEROS] = "zeros",
    [FAULT_ONES] = "ones", [FAULT_DELAY] = "delay", [FAULT_DROP] = "drop", [FAULT_SHORT] = "short",
};

// xorshift32. Called from several tasks without a lock: a race only hands two callers the same number
static uint32_t state = 1u;

static uint32_t next_random(void) {
    uint32_t x = state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return x;
}

void fault_inject_init(void) {
#ifdef FAULT_SEED
    state = FAULT_SEED;
#else
    rand_sync_enable(&RAND_0); // RAND_0 is set up by system_init()
    state = rand_sync_read32(&RAND_0);
#endif
    if (state == 0u) {
        state = 1u; // xorshift stays at 0 forever
    }
    const uint32_t seed = state;
    warning("fault_inject: DRIVER FAULTS ARE INJECTED IN THIS BUILD (seed %lu)\n", (unsigned long)seed);
#ifdef FAULT_GYRO
    warning("fault_inject: gyro misbehaves 1 in %lu\n", (unsigned long)FAULT_GYRO);
#endif
#ifdef FAULT_MAGNETOMETER
    warning("fault_inject: magnetometer misbehaves 1 in %lu\n", (unsigned long)FAULT_MAGNETOMETER);
#endif
#ifdef FAULT_MRAM
#ifdef FAULT_MRAM_CHIP
    warning("fault_inject: mram misbehaves 1 in %lu, chip %u only\n", (unsigned long)FAULT_MRAM, (unsigned)FAULT_MRAM_CHIP);
#else
    warning("fault_inject: mram misbehaves 1 in %lu\n", (unsigned long)FAULT_MRAM);
#endif
#endif
#ifdef FAULT_CAMERA
    warning("fault_inject: camera misbehaves 1 in %lu\n", (unsigned long)FAULT_CAMERA);
#endif
}

// One of the kinds set in `kinds`, uniformly
static fault_kind_t pick_kind(uint32_t kinds) {
    uint32_t count = 0;
    for (uint32_t k = 0; k < 32u; k++) {
        count += (kinds >> k) & 1u;
    }
    if (count == 0u) {
        return FAULT_NONE;
    }
    uint32_t n = next_random() % count;
    for (uint32_t k = 0; k < 32u; k++) {
        if (((kinds >> k) & 1u) && n-- == 0u) {
            return (fault_kind_t)k;
        }
    }
    return FAULT_NONE;
}

fault_kind_t fault_inject(const char *device, uint32_t one_in, uint32_t kinds, uint8_t *data, size_t len, const uint8_t *previous) {
    if (one_in == 0u || next_random() % one_in != 0u) {
        return FAULT_NONE;
    }
    fault_kind_t kind = pick_kind(kinds);
    if (kind == FAULT_STUCK && (previous == NULL || data == NULL)) {
        kind = FAULT_FLIP;
    }
    if ((kind == FAULT_FLIP || kind == FAULT_ZEROS || kind == FAULT_ONES) && (data == NULL || len == 0u)) {
        kind = FAULT_DELAY; // Nothing to change: stall instead
    }

    uint32_t detail = 0; // The flipped bit or the stall, for the log
    switch (kind) {
        case FAULT_FLIP:
            detail = next_random() % (uint32_t)(len * 8u);
            data[detail / 8u] ^= (uint8_t)(0x80u >> (detail % 8u));
            break;
        case FAULT_STUCK:
            memmove(data, previous, len);
            break;
        case FAULT_ZEROS:
            memset(data, 0x00, len);
            break;
        case FAULT_ONES:
            memset(data, 0xFF, len);
            break;
        case FAULT_DELAY:
            detail = 1u + next_random() % FAULT_DELAY_MAX_MS;
            break;
        default:
            break;
    }
    warning("fault_inject: %s %s %lu\n", device, kind_names[kind], (unsigned long)detail);
    if (kind == FAULT_DELAY) {
        os_delay_ms(detail); // After the log line, so the line is out before a stall that trips a watchdog
    }
    return kind;
}

#endif // FAULT_INJECT
