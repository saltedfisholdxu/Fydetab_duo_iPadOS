// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../PanelState.h"
#include "../FydetabAccelMath.h"
#include <cassert>
#include <cstdio>

int main() {
  fydetab_backlight::PanelState p;
  assert(p.update(true, true));      // boot closed, no frames yet
  assert(p.update(false, false));    // display starts late
  assert(!p.update(true, false));    // open
  assert(p.update(false, true));     // lock
  assert(p.update(true, true));
  assert(p.update(true, false));     // still locked
  assert(!p.update(false, false));
  assert(p.update(true, true));
  assert(p.update(false, true));
  assert(p.update(false, false));    // wake while covered
  assert(p.update(true, true));
  assert(!p.update(true, false));

  fydetab_accel::RotationBoost b;
  assert(!b.sample(-8767, -158, -4343, 0));
  assert(!b.sample(-6100, -6050, -4900, 50000));
  assert(!b.sample(0, 0, -9999, 100000));
  assert(b.sample(-3505, -6547, -6757, 150000));
  int hints = 0;
  for (uint64_t t=200000; t<=2000000; t+=50000) {
    if (b.sample(0, -9999, 0, t)) {
      assert(t<800000);
      ++hints;
    }
  }
  assert(hints==6);
  assert(b.sample(0, 9800, 0, 2050000));  // 180 degrees
  assert(!b.sample(0, 9800, 0, 3000000));
  std::puts("panel state and rotation boost: OK");
}
