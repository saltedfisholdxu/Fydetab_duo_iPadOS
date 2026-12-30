// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

namespace fydetab_backlight {

// Both callers hold the same backlight lock. A display wake while closed must
// take effect on open, and opening must never override an outstanding blank.
struct PanelState {
  bool displayBlank = false;
  bool lidClosed = false;
  bool update(bool fromLid, bool off) {
    if (fromLid) lidClosed = off;
    else displayBlank = off;
    return lidClosed || displayBlank;
  }
};

}  // namespace fydetab_backlight
