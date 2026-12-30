// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Evb10AudioAbi.h"

// Control calls hold the plug-in lock. The real-time input callback never
// locks, calls IOKit, or turns the hardware on from a playback operation.
static inline void evb10InputArm(Evb10AudioControl *c, uint64_t startHost) {
    // Mark the first read of each session with its own start time. A delayed
    // callback from before StopIO cannot acquire a fresh session by mistake.
    const uint64_t marker = startHost ? startHost | EVB10_AUDIO_READ_PENDING : EVB10_AUDIO_READ_DISABLED;
    __atomic_store_n(&c->input_read_host, marker, __ATOMIC_RELEASE);
}

static inline int evb10InputDemand(Evb10AudioControl *c, uint64_t host) {
    uint64_t prev = __atomic_load_n(&c->input_read_host, __ATOMIC_ACQUIRE);
    if (!host || (host & EVB10_AUDIO_READ_PENDING) || !prev || prev == EVB10_AUDIO_READ_DISABLED) return 0;
    if ((prev & EVB10_AUDIO_READ_PENDING) && host < (prev & ~EVB10_AUDIO_READ_PENDING)) return 0;
    // Never move time backwards if another IO context already renewed the
    // same session. The caller rechecks the session after copying samples.
    if (prev < host || (prev & EVB10_AUDIO_READ_PENDING)) {
        if (__atomic_compare_exchange_n(&c->input_read_host, &prev, host, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 1;
    }
    return prev != 0 && !(prev & EVB10_AUDIO_READ_PENDING);
}

typedef struct {
    uint32_t before, hit, after, invalid, nonzero;
} Evb10InputCounts;

static inline Evb10InputCounts evb10InputCopy(const Evb10AudioControl *c, const int16_t *ring,
                                  uint64_t sessionStart, double sampleTime,
                                  uint32_t frames, float *dst) {
    const uint64_t end = __atomic_load_n(&c->in_written, __ATOMIC_ACQUIRE);
    uint64_t first = __atomic_load_n(&c->in_valid_from, __ATOMIC_ACQUIRE);
    if (end > EVB10_AUDIO_RING_FRAMES && first < end - EVB10_AUDIO_RING_FRAMES)
        first = end - EVB10_AUDIO_RING_FRAMES;
    if (first < sessionStart) first = sessionStart;
    // A negative input timestamp is normal at startup. Reject invalid and
    // unrepresentable sample ranges before the floating-point conversion.
    Evb10InputCounts counts = {0};
    if (!(sampleTime >= 0 && sampleTime < 0x1p63) || first >= end) {
        counts.invalid = frames;
        for (uint32_t i = 0; i < frames; ++i) dst[i] = 0;
        return counts;
    }
    uint64_t t = (uint64_t)sampleTime;
    for (uint32_t i = 0; i < frames; ++i, ++t) {
        int16_t value = 0;
        if (t < first) ++counts.before;
        else if (t >= end) ++counts.after;
        else {
            value = ring[t % EVB10_AUDIO_RING_FRAMES];
            ++counts.hit;
            counts.nonzero += value != 0;
        }
        dst[i] = value / 32768.0f;
    }
    return counts;
}
