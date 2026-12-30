// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../WifiLqm.h"
#include <cassert>
#include <cstdio>

using namespace fydetab_wifi;

int main() {
  LqmSummary s{};
  fillLqmSummary(s, -52, 45000, 39000);
  assert(s.cca == 10);
  assert(s.rssi == -52);
  assert(s.snr == 43);
  assert(s.data_stall_score == 0);
  assert(s.net_score == 100);
  assert(s.tx_retries == 0 && s.tx_fails == 0 && s.tx_frames == 45000);
  assert(s.rx_fcs == 0 && s.rx_plcp == 0 && s.rx_crs == 0);
  assert(s.rx_good_plcps == 39000 && s.rx_ucast_frames == 39000 && s.rx_total_frames == 39000);
  for (size_t i = 0; i < sizeof(s.dbg_logs); ++i) assert(s.dbg_logs[i] == 0);

  // Guard non-negative or out-of-range signal_dbm against bogus positive RSSI.
  fillLqmSummary(s, 0, 1, 2);
  assert(s.rssi == -60 && s.snr == 35);
  fillLqmSummary(s, -125, 1, 2);
  assert(s.rssi == -60 && s.snr == 35);
  fillLqmSummary(s, -100, 1, 2);
  assert(s.rssi == -100 && s.snr == 0);

  // Verify raw byte positions match 21H461 IO80211.framework @ 0x1dfd86bbc.
  fillLqmSummary(s, -53, 123, 456);
  const auto *raw = reinterpret_cast<const uint8_t *>(&s);
  assert(static_cast<int8_t>(raw[0]) == 10);
  assert(static_cast<int8_t>(raw[1]) == -53);
  int16_t snrRaw = 0;
  memcpy(&snrRaw, raw + 2, 2);
  assert(snrRaw == 42);
  int32_t stall = -1, netScore = -1;
  memcpy(&stall, raw + 4, 4);
  memcpy(&netScore, raw + 8, 4);
  assert(stall == 0 && netScore == 100);
  int64_t txF = 0, rxGood = 0, rxTotal = 0;
  memcpy(&txF, raw + 32, 8);
  memcpy(&rxGood, raw + 120, 8);
  memcpy(&rxTotal, raw + 144, 8);
  assert(txF == 123 && rxGood == 456 && rxTotal == 456);
  std::puts("Wi-Fi LQM summary (ioctl 386, 5536B): layout, offsets, clamping passed");
}
