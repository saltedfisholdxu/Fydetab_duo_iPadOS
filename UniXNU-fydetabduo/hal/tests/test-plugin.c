// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run the real plug-in callbacks on a macOS host with in-memory rings.
#include <assert.h>
#include <stdio.h>
#include <IOKit/IOKitLib.h>
#include "Evb10AudioAbi.h"

static Evb10PdmStats *stats;
static unsigned calls[4];
static int rejectArm;
static kern_return_t fakeCall(mach_port_t connection, uint32_t selector, const uint64_t *input,
                              uint32_t inputCount, uint64_t *output, uint32_t *outputCount) {
    assert(connection == 1 && selector < 4 && !input && !inputCount && !output && !outputCount);
    ++calls[selector];
    return rejectArm && selector == Evb10AudioStartInput ? KERN_FAILURE : KERN_SUCCESS;
}
#define IOConnectCallScalarMethod fakeCall
#define FYDETAB_HAL_HOST_TEST 1
#include "../Evb10AudioPlugIn.c"

static void active(UInt32 enabled) {
    const AudioObjectPropertyAddress prop = {kAudioStreamPropertyIsActive, kAudioObjectPropertyScopeGlobal, 0};
    assert(!setProperty(kInStream, &prop, sizeof enabled, &enabled));
}

static void readBlock(Float32 *data, uint64_t first) {
    AudioServerPlugInIOCycleInfo cycle = {0};
    cycle.mInputTime.mSampleTime = (Float64)first;
    assert(!DoIOOperation(NULL, kDevice, kInStream, 1, kAudioServerPlugInIOOperationReadInput,
                          4, &cycle, data, NULL));
}

static void checkWindow(uint64_t start, unsigned before, unsigned hit, unsigned after,
                        unsigned invalid, unsigned nonzero) {
    AudioServerPlugInIOCycleInfo cycle = {0};
    cycle.mInputTime.mSampleTime = (Float64)start;
    Float32 data[128];
    assert(!DoIOOperation(NULL, kDevice, kInStream, 1, kAudioServerPlugInIOOperationReadInput,
                          128, &cycle, data, NULL));
    unsigned returned = 0;
    for (unsigned i = 0; i < 128; ++i) returned += data[i] != 0;
    assert(returned == nonzero);
    assert(stats->before == before && stats->hit == hit && stats->after == after);
    assert(stats->invalid == invalid && stats->nonzero == nonzero);
    assert(before + hit + after + invalid == 128);
    stats->before = stats->hit = stats->after = stats->invalid = stats->nonzero = 0;
}

int main(void) {
    static union { Evb10AudioControl control; unsigned char page[4096]; } page;
    static int16_t samples[EVB10_AUDIO_RING_FRAMES];
    Float32 data[4] = {0};
    gControl = &page.control;
    gIn = samples;
    gConnect = 1;
    gHostTicksPerFrame = 500;
    gControl->anchor_host = mach_absolute_time();
    gControl->pdm_enabled = 1;
    stats = (Evb10PdmStats *)(page.page + EVB10_PDM_STATS_OFFSET);
    assert(!inputStats(gControl, sizeof page)); // Older kernel.
    stats->cap = EVB10_PDM_STATS_CAP;
    assert(!inputStats(gControl, 4095));
    gControl->pdm_enabled = 0;
    assert(!inputStats(gControl, sizeof page));
    assert(!stats->ready);
    gControl->pdm_enabled = 1;
    gInputStats = inputStats(gControl, sizeof page);
    assert(gInputStats == stats && stats->ready == EVB10_PDM_STATS_READY);
    evb10InputArm(gControl, 0);
    assert(!StartIO(NULL, kDevice, 1));
    assert(!StartIO(NULL, kDevice, 2));
    assert(calls[Evb10AudioStartOutput] == 1 && calls[Evb10AudioStartInput] == 1);
    assert(!evb10AudioReadRecent(gControl, mach_absolute_time(), UINT64_MAX));
    active(0);
    readBlock(data, 0);
    assert(!evb10AudioReadRecent(gControl, mach_absolute_time(), UINT64_MAX));
    active(1);
    const uint64_t t = atomic_load(&gInputFirst) + 10;
    const uint64_t base = t + 256;
    gControl->in_valid_from = base;
    gControl->in_written = base + 128;
    stats->invalid = 0; // Discard the earlier inactive read.
    checkWindow(base - 128, 128, 0, 0, 0, 0);
    checkWindow(base, 0, 128, 0, 0, 0);
    checkWindow(base + 128, 0, 0, 128, 0, 0);
    samples[base % EVB10_AUDIO_RING_FRAMES] = -1;
    samples[(base + 127) % EVB10_AUDIO_RING_FRAMES] = 1;
    checkWindow(base, 0, 128, 0, 0, 2);
    checkWindow(base - 64, 64, 64, 0, 0, 1);
    checkWindow(base + 64, 0, 64, 64, 0, 1);
    gControl->in_written = 0;
    checkWindow(base, 0, 0, 0, 128, 0);
    gControl->in_valid_from = 0;
    samples[t % EVB10_AUDIO_RING_FRAMES] = 16384;
    gControl->in_written = t + 4;
    readBlock(data, t);
    assert(data[0] == 0.5f && evb10AudioReadRecent(gControl, mach_absolute_time(), UINT64_MAX));
    assert(!StopIO(NULL, kDevice, 1));
    assert(!calls[Evb10AudioStopInput]);
    assert(stats->hit == 4 && stats->nonzero == 1);
    active(0);
    readBlock(data, t);
    assert(!data[0] && gControl->input_read_host == EVB10_AUDIO_READ_DISABLED);
    active(1);
    assert(!StopIO(NULL, kDevice, 2));
    readBlock(data, t);
    assert(!data[0] && gControl->input_read_host == EVB10_AUDIO_READ_DISABLED);
    assert(calls[Evb10AudioStopInput] == 1 && calls[Evb10AudioStopOutput] == 1);
    assert(inputStats(gControl, sizeof page) == stats);
    assert(stats->hit == 4 && stats->nonzero == 1 && stats->invalid == 8);
    stats->cap = stats->ready = 0; // Simulate an older kernel.
    gInputStats = inputStats(gControl, sizeof page);
    assert(!gInputStats && !stats->ready);
    assert(!StartIO(NULL, kDevice, 1));
    const uint64_t legacyTime = atomic_load(&gInputFirst) + 10;
    samples[legacyTime % EVB10_AUDIO_RING_FRAMES] = 16384;
    gControl->in_written = legacyTime + 4;
    readBlock(data, legacyTime);
    assert(data[0] == 0.5f && !stats->ready && stats->hit == 4 && stats->nonzero == 1);
    assert(!StopIO(NULL, kDevice, 1));
    gControl->in_written = t + 4;
    rejectArm = 1;
    assert(!StartIO(NULL, kDevice, 1));
    active(0);
    active(1);
    readBlock(data, t);
    assert(!data[0] && gControl->input_read_host == EVB10_AUDIO_READ_DISABLED);
    assert(!StopIO(NULL, kDevice, 1));
    rejectArm = 0;
    gControl->pdm_enabled = 0;
    assert(!StartIO(NULL, kDevice, 1));
    readBlock(data, t);
    assert(data[0] == 0.5f && gControl->input_read_host == EVB10_AUDIO_READ_DISABLED);
    assert(!StopIO(NULL, kDevice, 1));
    puts("PASS: plug-in stream gating, concurrent clients, failed arm and legacy input");
}
