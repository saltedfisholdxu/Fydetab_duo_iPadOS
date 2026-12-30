// SPDX-License-Identifier: BSD-2-Clause-Patent
// 21H461 IO80211.framework APPLE80211_IOC_LQM_SUMMARY (ioctl 386, 5536 bytes).
// Offsets verified directly from 21H461 IO80211.framework @ 0x1dfd86bbc..0x1dfd8716c:
//   +0x00 int8_t   cca              (LQM_SUMMARY_CCA)
//   +0x01 int8_t   rssi             (LQM_SUMMARY_RSSI)
//   +0x02 int16_t  snr              (LQM_SUMMARY_SNR)
//   +0x04 int32_t  data_stall_score (LQM_SUMMARY_DATA_STALL_SCORE)
//   +0x08 int32_t  net_score        (LQM_SUMMARY_NET_SCORE)
//   +0x10 int64_t  tx_retries       (LQM_SUMMARY_TX_RETRIES)
//   +0x18 int64_t  tx_fails         (LQM_SUMMARY_TX_FAILS)
//   +0x20 int64_t  tx_frames        (LQM_SUMMARY_TX_FRAMES)
//   +0x28..+0x98   RX counters      (good PLCPs @ +0x78, ucast @ +0x80, total @ +0x90)
//   +0xa0..+0x159f debug log strings (16 * 256 + 5 * 256 = 5376 bytes, NUL-terminated)
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace fydetab_wifi {

// A firmware command pumps network events while waiting. Even if the link
// is up again at completion, a sample from the preceding AP must be dropped.
struct RssiLink {
  bool active;
  unsigned generation;
  bool accepts(RssiLink after, int status, int32_t dbm) const {
    return active && after.active && generation == after.generation &&
           status == 0 && dbm >= -120 && dbm < 0;
  }
};

// 21H461 IO80211 __eventRead and __dispatchlqmChangedEvent. Only mark
// measured RSSI valid. Leave optional per-chain, SNR and noise flags clear.
constexpr uint32_t kRssiChanged = 39;
struct RssiEvent {
  uint8_t valid;
  uint8_t reserved0[3];
  int32_t rssi;
  uint8_t reserved1[20];
  uint32_t txFrames;
  uint32_t reserved2;
  uint32_t rxFrames;
  uint8_t reserved3[144];
};
static_assert(sizeof(RssiEvent) == 184 && offsetof(RssiEvent, rssi) == 4 &&
              offsetof(RssiEvent, txFrames) == 28 && offsetof(RssiEvent, rxFrames) == 36,
              "21H461 APPLE80211_M_RSSI_CHANGED layout");

struct EventData {
  uint8_t bytes[16 + sizeof(RssiEvent)];
  size_t pack(const void *payload, size_t length) {
    if (length > sizeof(bytes) - 16 || (length && !payload)) return 0;
    memset(bytes, 0, 16);
    memcpy(bytes, "en0", 3);
    if (length) memcpy(bytes + 16, payload, length);
    return 16 + length;
  }
};

struct LqmSummary {
  int8_t cca;
  int8_t rssi;
  int16_t snr;
  int32_t data_stall_score;
  int32_t net_score;
  uint32_t reserved0;
  int64_t tx_retries;
  int64_t tx_fails;
  int64_t tx_frames;
  int64_t rx_fcs;
  int64_t rx_plcp;
  int64_t rx_crs;
  int64_t rx_dup;
  int64_t rx_ampdu_dup;
  int64_t rx_ucast_replay;
  int64_t rx_ucast_decrypt;
  int64_t rx_mcast_replay;
  int64_t rx_mcast_decrypt;
  int64_t rx_retries;
  int64_t rx_good_plcps;
  int64_t rx_ucast_frames;
  int64_t rx_mcast_frames;
  int64_t rx_total_frames;
  int64_t rx_rts_ucast;
  char dbg_logs[5376];
};

static_assert(sizeof(LqmSummary) == 5536, "APPLE80211_IOC_LQM_SUMMARY size must be 5536 bytes");
static_assert(offsetof(LqmSummary, cca) == 0, "cca offset");
static_assert(offsetof(LqmSummary, rssi) == 1, "rssi offset");
static_assert(offsetof(LqmSummary, snr) == 2, "snr offset");
static_assert(offsetof(LqmSummary, data_stall_score) == 4, "data_stall_score offset");
static_assert(offsetof(LqmSummary, net_score) == 8, "net_score offset");
static_assert(offsetof(LqmSummary, tx_retries) == 16, "tx_retries offset");
static_assert(offsetof(LqmSummary, tx_fails) == 24, "tx_fails offset");
static_assert(offsetof(LqmSummary, tx_frames) == 32, "tx_frames offset");
static_assert(offsetof(LqmSummary, rx_good_plcps) == 120, "rx_good_plcps offset");
static_assert(offsetof(LqmSummary, rx_ucast_frames) == 128, "rx_ucast_frames offset");
static_assert(offsetof(LqmSummary, rx_total_frames) == 144, "rx_total_frames offset");
static_assert(offsetof(LqmSummary, dbg_logs) == 160, "dbg_logs offset");

inline void fillLqmSummary(LqmSummary &out, int8_t rawSignalDbm, uint64_t txFrames, uint64_t rxFrames) {
  memset(&out, 0, sizeof(out));
  const int8_t rssi = (rawSignalDbm < 0 && rawSignalDbm >= -120) ? rawSignalDbm : static_cast<int8_t>(-60);
  const int32_t snr = static_cast<int32_t>(rssi) + 95;
  out.cca = 10;
  out.rssi = rssi;
  out.snr = static_cast<int16_t>(snr > 0 ? snr : 0);
  out.data_stall_score = 0;
  out.net_score = 100;
  out.tx_frames = static_cast<int64_t>(txFrames);
  out.rx_good_plcps = static_cast<int64_t>(rxFrames);
  out.rx_ucast_frames = static_cast<int64_t>(rxFrames);
  out.rx_total_frames = static_cast<int64_t>(rxFrames);
}

}  // namespace fydetab_wifi
