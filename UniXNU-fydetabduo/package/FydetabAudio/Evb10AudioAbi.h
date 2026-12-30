/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared-memory ABI between FydetabAudio (IOService class "Evb10Audio") and the iPadOS CoreAudio HAL plug-in (hal/Evb10AudioPlugIn.c).
 *
 * Derived from UniXNU-evb10 / UniXNU-sheng (BSD-2-Clause-Patent). Kept ABI- and class-name-compatible with
 * evb10-userland-mounts.patch (which union-mounts /private/var/ngpu/audio over /System/Library/Audio/Plug-Ins/HAL).
 *
 * Memory type 0 = 4 KiB control/diag/trace page; 1 = playback ring (65536 stereo s16 frames); 2 = capture ring (65536 mono s16 frames).
 */
#ifndef EVB10_AUDIO_ABI_H
#define EVB10_AUDIO_ABI_H
#include <stdint.h>

#define EVB10_AUDIO_CLASS "Evb10Audio"
#define EVB10_AUDIO_MAGIC 0x45313041u         /* 'E10A' */
#define EVB10_AUDIO_VERSION 1u
#define EVB10_AUDIO_RATE 48000u
#define EVB10_AUDIO_OUT_CHANNELS 2u
#define EVB10_AUDIO_IN_CHANNELS 1u
#define EVB10_AUDIO_PERIOD_FRAMES 480u        /* 10 ms: unit of plug-in safety offset */
#define EVB10_AUDIO_RING_FRAMES 65536u        /* 1.37 s ring buffer */

enum {Evb10AudioMemoryControl = 0, Evb10AudioMemoryOutput = 1, Evb10AudioMemoryInput = 2};
enum {Evb10AudioStartOutput = 0, Evb10AudioStopOutput = 1, Evb10AudioStartInput = 2, Evb10AudioStopInput = 3};
enum {Evb10AudioOutputRunning = 1u << 0, Evb10AudioInputRunning = 1u << 1, Evb10AudioHardwareOn = 1u << 2};

typedef struct {
    uint32_t magic, version;
    uint32_t rate, out_channels, in_channels, period_frames, ring_frames, lead_frames;
    volatile uint32_t state;
    uint32_t fifo_frames;
    uint64_t ticks_per_frame_q32;
    volatile uint64_t anchor_host;
    volatile uint64_t out_frames;
    volatile uint64_t in_frames;
    volatile uint32_t out_late;
    volatile uint32_t in_late;
    volatile uint32_t out_seq, in_seq;
    volatile uint64_t out_written;
    volatile uint64_t in_written;
    volatile uint64_t out_written_host;
    volatile uint32_t out_holes;
    volatile uint32_t out_skipped_frames;
    volatile uint32_t out_peak, in_peak;
    volatile uint32_t wakeups, max_gap_us;
    /* Optional v1 extension in the zeroed space before diagnostics. A legacy
     * plug-in never publishes a read time, so cannot start PDM capture. */
    uint32_t pdm_enabled;
    volatile uint64_t input_read_host;
    volatile uint64_t in_valid_from;
} Evb10AudioControl;

/* Only a real input callback renews demand. Stop and stream deactivation
 * disarm the timestamp, even when playback holds the device open. */
#define EVB10_AUDIO_READ_PENDING ((uint64_t)1 << 63)
#define EVB10_AUDIO_READ_DISABLED (~(uint64_t)0)
static inline int evb10AudioReadTimeRecent(uint64_t last, uint64_t now, uint64_t timeout) {
    return last && !(last & EVB10_AUDIO_READ_PENDING) && now >= last && now - last < timeout;
}
static inline int evb10AudioReadRecent(const Evb10AudioControl *c, uint64_t now, uint64_t timeout) {
    return evb10AudioReadTimeRecent(__atomic_load_n(&c->input_read_host, __ATOMIC_ACQUIRE), now, timeout);
}

/* Optional statistics in the v1 control page, bytes [1920, 2048).
 * Kernel publishes cap, HAL publishes ready (release/acquire). Counters
 * are independent relaxed atomics, cumulative for the page lifetime. */
#define EVB10_PDM_STATS_OFFSET 1920u
#define EVB10_PDM_STATS_CAP 0x50444331u   /* PDC1 */
#define EVB10_PDM_STATS_READY 0x50445231u /* PDR1 */
typedef struct Evb10PdmStats {
    uint32_t cap, ready;
    uint64_t before, hit, after, invalid, nonzero;
} Evb10PdmStats;

#define EVB10_AUDIO_DIAG_OFFSET 2048u
#define EVB10_AUDIO_DIAG_SLOTS 32u
typedef struct {
    volatile uint32_t count, loads;
    volatile uint32_t selector[EVB10_AUDIO_DIAG_SLOTS], where[EVB10_AUDIO_DIAG_SLOTS];
    volatile uint32_t volume_milli, volume_sets;
    volatile uint32_t mix_peak;
    volatile uint32_t in_misses;
    volatile int32_t ahead_min, ahead_max, behind_min, behind_max;
    volatile uint32_t io_frames, writes;
    volatile uint32_t overlaps, overlap_max;
    volatile uint32_t frames_total, gaps, gap_frames;
    volatile uint32_t interval[6];
    volatile uint64_t last_end, last_host;
    volatile int32_t skew_min, skew_max;
    volatile int32_t io_pri, io_base, io_policy, io_tc, io_pri_min;
    volatile uint32_t io_period, io_computation, io_constraint;
    volatile uint32_t host_clock;
    volatile int32_t host_clock_result;
} Evb10AudioDiag;

#define EVB10_AUDIO_TRACE_OFFSET 2560u
#define EVB10_AUDIO_TRACE_SLOTS 128u
typedef struct {
    volatile uint32_t count;
    volatile uint32_t entry[EVB10_AUDIO_TRACE_SLOTS][2];
} Evb10AudioTrace;

#ifdef __cplusplus
#define EVB10_AUDIO_ASSERT static_assert
#else
#define EVB10_AUDIO_ASSERT _Static_assert
#endif
EVB10_AUDIO_ASSERT(sizeof(Evb10AudioControl) <= EVB10_PDM_STATS_OFFSET, "control overlaps PDM statistics");
EVB10_AUDIO_ASSERT(EVB10_PDM_STATS_OFFSET + 128u == EVB10_AUDIO_DIAG_OFFSET, "reserve 128 bytes before diagnostics");
EVB10_AUDIO_ASSERT(sizeof(Evb10PdmStats) == 48 && sizeof(Evb10PdmStats) <= 128u, "PDM statistics layout");
EVB10_AUDIO_ASSERT(EVB10_PDM_STATS_OFFSET % 8 == 0 && __alignof__(Evb10PdmStats) == 8 &&
                   __builtin_offsetof(Evb10PdmStats, before) == 8, "aligned PDM counters");
EVB10_AUDIO_ASSERT(EVB10_AUDIO_DIAG_OFFSET + sizeof(Evb10AudioDiag) <= EVB10_AUDIO_TRACE_OFFSET, "the diagnostics must end before the trace");
EVB10_AUDIO_ASSERT(EVB10_AUDIO_TRACE_OFFSET + sizeof(Evb10AudioTrace) <= 4096, "the control page is one 4 KiB page");

#endif
