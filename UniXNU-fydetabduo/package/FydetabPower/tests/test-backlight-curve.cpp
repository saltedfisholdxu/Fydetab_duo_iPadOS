// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined test-backlight-curve.cpp -o /tmp/test-bl-curve && /tmp/test-bl-curve
#include "../BacklightCurve.h"
#include <cassert>
#include <cstdio>

using namespace fydetab_backlight;

int main() {
  // 1. levelToDuty monotonicity, bounds, and stability floor.
  assert(levelToDuty(0, 600) == 0);
  assert(levelToDuty(1024, 600) == 600);
  assert(levelToDuty(2000, 600) == 600);
  assert(levelToDuty(500, 0) == 0);
  uint32_t prev = 0;
  for (uint32_t lvl = 1; lvl <= kMaxLevel; ++lvl) {
    const uint32_t d = levelToDuty(lvl, 600);
    assert(d >= 42 && d <= 600);
    assert(d >= prev);
    prev = d;
  }

  // 2. UEFI boot default (480 / 600 = 80%) round-trips cleanly.
  const uint32_t bootLvl = dutyToLevel(480, 600);
  assert(bootLvl >= 790 && bootLvl <= 815);
  assert(levelToDuty(bootLvl, 600) == 480);
  assert(dutyToLevel(0, 600) == 0);
  assert(dutyToLevel(1, 600) == 1);
  assert(dutyToLevel(600, 600) == kMaxLevel);

  // 3. nitsQ16ToLevel mapping.
  assert(nitsQ16ToLevel(0) == 0);
  assert(nitsQ16ToLevel(-100) == 0);
  assert(nitsQ16ToLevel(1) == 1);  // positive nits never blank the panel
  assert(nitsQ16ToLevel(static_cast<int32_t>(kMaxNits << 16)) == kMaxLevel);
  assert(nitsQ16ToLevel(static_cast<int32_t>(700 << 16)) == kMaxLevel);
  const uint32_t half = nitsQ16ToLevel(static_cast<int32_t>(250 << 16));
  assert(half == 512);

  // 4. FadePeriod 16.16 clamping and FadePlan stepping (up, down, immediate, override).
  assert(fadePeriodQ16ToMs(0) == 0);
  assert(fadePeriodQ16ToMs(-65536) == 0);
  assert(fadePeriodQ16ToMs(65536) == 1000);
  assert(fadePeriodQ16ToMs(65536 / 4) == 250);
  assert(fadePeriodQ16ToMs(10LL * 65536) == kMaxFadeMs);

  FadePlan fp;
  assert(!fp.begin(500, 500, 200) && !fp.active);
  assert(fp.begin(500, 800, 0) && !fp.active && fp.currentLevel == 800);
  assert(!fp.begin(800, 200, 160) && fp.active && fp.totalSteps == 10);
  uint32_t cur = 800;
  unsigned ticks = 0;
  while (fp.active) {
    uint32_t next = 0;
    const bool more = fp.advance(next);
    assert(next <= cur);
    cur = next;
    ++ticks;
    if (!more) assert(!fp.active);
  }
  assert(ticks == 10 && cur == 200);

  // Mid-fade override reverses direction cleanly.
  assert(!fp.begin(200, 1000, 320) && fp.active);
  uint32_t mid = 0;
  assert(fp.advance(mid) && mid > 200 && mid < 1000);
  assert(!fp.begin(mid, 0, 160) && fp.active);
  while (fp.active) fp.advance(mid);
  assert(mid == 0);

  // 5. LED register masks strictly touch only GPIO3_C1 (bit 1) and GPIO3_C2 (bit 2).
  assert((kLedMuxGpio >> 16) == 0x0ff0u && (kLedMuxGpio & 0xffffu) == 0x0000u);
  assert((kLedDirOut >> 16) == 0x0006u && (kLedDirOut & 0xffffu) == 0x0006u);
  assert(encodeLedDrH(true, false) == 0x00060002u);
  assert(encodeLedDrH(false, true) == 0x00060004u);
  assert(encodeLedDrH(false, false) == 0x00060000u);
  // Verify bit 6 (LCD_RST_N) and bit 9 (Wi-Fi PERST#) are completely outside the write mask.
  assert(((encodeLedDrH(true, true) >> 16) & ((1u << 6) | (1u << 9) | (0xfu << 10))) == 0u);

  std::puts("test-backlight-curve: all tests passed");
  return 0;
}
