// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../Evb10Input.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

int main(void) {
    Evb10AudioControl c = {0};
    evb10InputArm(&c, 0);
    assert(!evb10InputDemand(&c, 12));
    evb10InputArm(&c, 15);
    uint64_t saved = c.input_read_host;
    assert(!evb10AudioReadRecent(&c, 20, 10));
    assert(evb10InputDemand(&c, 21));
    assert(evb10InputDemand(&c, 20));
    assert(c.input_read_host == 21);
    assert(!evb10AudioReadRecent(&c, 20, 10));
    assert(evb10AudioReadRecent(&c, 30, 10));
    assert(!evb10AudioReadRecent(&c, 31, 10));
    evb10InputArm(&c, 0);
    assert(!evb10InputDemand(&c, 32));
    assert(!evb10AudioReadRecent(&c, 32, 10));
    evb10InputArm(&c, 33);
    assert(!evb10InputDemand(&c, 32));
    assert(!__atomic_compare_exchange_n(&c.input_read_host, &saved, 19, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    assert(!evb10AudioReadRecent(&c, 33, 10));

    static int16_t ring[EVB10_AUDIO_RING_FRAMES];
    float dst[4];
    const uint64_t w = EVB10_AUDIO_RING_FRAMES;
    c.in_written = w + 1;
    ring[w - 2] = 16384;
    ring[w - 1] = -32768;
    ring[0] = 8192;
    ring[1] = 4096;
    evb10InputCopy(&c, ring, 0, w - 2, 4, dst);
    assert(dst[0] == 0.5f && dst[1] == -1 && dst[2] == 0.25f && !dst[3]);
    evb10InputCopy(&c, ring, 0, 0, 2, dst);
    assert(!dst[0] && dst[1] == 0.125f);
    c.in_valid_from = w - 1;
    evb10InputCopy(&c, ring, 0, w - 2, 3, dst);
    assert(!dst[0] && dst[1] == -1 && dst[2] == 0.25f);
    evb10InputCopy(&c, ring, w, w - 2, 3, dst);
    assert(!dst[0] && !dst[1] && dst[2] == 0.25f);
    double bad[] = {-1.0, NAN, INFINITY, 0x1p64};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        evb10InputCopy(&c, ring, 0, bad[i], 4, dst);
        for (int j = 0; j < 4; ++j) assert(!dst[j]);
    }
    puts("PASS: CoreAudio input demand, session bounds and ring wrap");
}
