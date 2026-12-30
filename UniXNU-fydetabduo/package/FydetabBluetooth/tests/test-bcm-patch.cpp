// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../BcmPatch.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#ifdef FYDETAB_TEST_LOCAL_HCD
#include "bluetooth_fw.inc"
#endif

using namespace fydetab_bt;
using Bytes = std::vector<uint8_t>;

// Synthetic HCD, no firmware bytes.
static const Bytes sample = {0x4c, 0xfc, 5, 0, 0, 0x24, 0, 0x55,
                             0x4e, 0xfc, 4, 0xff, 0xff, 0xff, 0xff};
static unsigned progressSignals;
static void recordProgress() { ++progressSignals; }

struct FakePort {
  uint64_t us = 0, replyDelayUs = 0;
  unsigned baud = 115200, failBaud = 0, waits = 0;
  uint16_t failOp = 0, noCredit = 0, badLength = 0;
  bool mismatch = false;
  Bytes tx, rx;
  size_t cursor = 0;
  std::vector<Bytes> packets;
  Report report{};
  PatchProgress progress{};

  FakePort() { report.version = {11, 0x1234, 11, 15, 0x1111}; }
  uint64_t nowUs() { return us; }
  void sleepMs(unsigned ms) {
    assert(ms == 200 && cursor == rx.size() && tx.empty());
    ++waits;
    us += ms * 1000;
  }
  bool setBaud(uint32_t rate) {
    assert((rate == 1500000 && waits == 1 && baud == 115200) ||
           (rate == 115200 && waits == 3 && baud == 1500000));
    if (failBaud == rate) return false;
    baud = rate;
    return true;
  }
  bool send(uint8_t b, uint64_t) {
    assert(cursor == rx.size());
    tx.push_back(b);
    if (tx.size() < 4 || tx.size() < 4u + tx[3]) return true;
    assert(tx.front() == 1 && tx.size() == 4u + tx[3]);
    const uint16_t opcode = little16(tx.data() + 1);
    if (opcode == 0xfc18) assert(baud == 115200 && waits == 0);
    else if (opcode == 0xfc2e) assert(baud == 1500000 && waits == 1);
    else if (opcode == 0xfc4c || opcode == 0xfc4e) assert(baud == 1500000 && waits == 2);
    else assert((opcode == kReset || opcode == kReadVersion) && baud == 115200 && waits == 3);
    rx = {4, 14, 4, 1, tx[1], tx[2], 0};
    if (opcode == badLength) {
      ++rx[2];
      rx.push_back(0);
    }
    if (opcode == noCredit) rx[3] = 0;
    if (opcode == failOp) rx[6] = 12;
    else if (opcode == kReadVersion) {
      rx[2] = 12;
      rx.insert(rx.end(), {11, 0x78, 0x56, 11, 15, 0, 0x11, 0x11});
      if (mismatch) rx.back() = 0;
    }
    cursor = 0;
    packets.push_back(tx);
    tx.clear();
    return true;
  }
  bool receive(uint8_t &b, uint64_t) {
    if (cursor == rx.size()) return false;
    if (!cursor) us += replyDelayUs;
    b = rx[cursor++];
    return true;
  }
  void run(const char *expected, const Bytes &image = sample) {
    progressSignals = 0;
    const char *err = downloadBcmPatch(*this, report, image.data(), image.size(), progress, recordProgress);
    assert(progressSignals == progress.records / 8);
    assert(expected ? err && !std::strcmp(expected, err) : !err);
    if (expected) return;
    assert(baud == 115200 && waits == 3 && progress.rom.revision == 0x1234);
    assert(report.version.revision == 0x5678 && progress.records + 4 == packets.size());
    assert(packets[0] == Bytes({1, 0x18, 0xfc, 6, 0, 0, 0x60, 0xe3, 0x16, 0}));
    assert(packets[1] == Bytes({1, 0x2e, 0xfc, 0}));
    Bytes received;
    for (unsigned i = 2; i < progress.records + 2; ++i)
      received.insert(received.end(), packets[i].begin() + 1, packets[i].end());
    assert(received == image);
    assert(packets[packets.size() - 2] == Bytes({1, 3, 12, 0}));
    assert(packets.back() == Bytes({1, 1, 16, 0}));
  }
};

int main() {
  FakePort().run(nullptr);
  {
    // The 8th command is the launch. A rejected launch must not renew
    // the worker's prelaunch wait, even though every byte was sent.
    Bytes batch;
    for (unsigned i = 0; i < 7; ++i)
      batch.insert(batch.end(), sample.begin(), sample.begin() + 8);
    batch.insert(batch.end(), sample.begin() + 8, sample.end());
    FakePort port;
    port.failOp = 0xfc4e;
    port.run("command-failed", batch);
    assert(port.progress.records == 7 && !progressSignals);
    FakePort().run(nullptr, batch);
    assert(progressSignals == 1);
  }
  Bytes maximum = sample;
  maximum[2] = 255;
  maximum.insert(maximum.begin() + 8, 250, 0x55);
  FakePort().run(nullptr, maximum);
  for (size_t i = 0; i < sample.size(); ++i) {
    FakePort port;
    port.run(i ? "hcd-format" : "hcd-missing", Bytes(sample.begin(), sample.begin() + i));
    assert(port.packets.empty());
  }
  for (unsigned i : {0, 2, 5, 8, 10, 14}) {
    FakePort port;
    Bytes bad = sample;
    bad[i] = 0;
    port.run("hcd-format", bad);
    assert(port.packets.empty());
  }
  Bytes bad = sample;
  bad.push_back(1);
  FakePort().run("hcd-format", bad);
  assert(!validBcmPatch(nullptr, 1) && !validBcmPatch(sample.data(), 131073));
  {
    FakePort port;
    port.report.version.manufacturer = 0;
    port.run("hcd-wrong-rom");
    assert(port.packets.empty());
  }
  {
    FakePort port;
    port.report.version.subversion = 0x1112;
    port.run("hcd-wrong-rom");
    assert(port.packets.empty());
  }
  for (unsigned op : {0xfc18, 0xfc2e, 0xfc4c, 0xfc4e, 0x0c03, 0x1001}) {
    FakePort port;
    port.failOp = op;
    port.run("command-failed");
    assert(port.report.opcode == op && port.report.status == 12);
    if (op == 0xfc4c) assert(port.progress.records == 0);
    if (op == 0xfc4e) assert(port.progress.records == 1);
  }
  {
    FakePort port;
    port.noCredit = 0xfc4c;
    port.run("no-command-credit");
    assert(port.progress.records == 0);
  }
  {
    FakePort port;
    port.badLength = 0xfc4c;
    port.run("bad-vendor-length");
    assert(port.progress.records == 0);
  }
  {
    Bytes slow;
    for (unsigned i = 0; i < 90; ++i)
      slow.insert(slow.end(), sample.begin(), sample.begin() + 8);
    slow.insert(slow.end(), sample.begin() + 8, sample.end());
    FakePort port;
    port.replyDelayUs = 200000;
    port.run("hcd-timeout", slow);
    assert(port.progress.records > 0 && port.progress.records < 90);
  }
  {
    FakePort port;
    port.failBaud = 1500000;
    port.run("hcd-fast-baud");
    assert(port.packets.size() == 1);
  }
  {
    FakePort port;
    port.failBaud = 115200;
    port.run("hcd-boot-baud");
    assert(port.packets.size() == 4);
  }
  {
    FakePort port;
    port.mismatch = true;
    port.run("hcd-wrong-version");
  }
#ifdef FYDETAB_TEST_LOCAL_HCD
  FakePort port;
  port.run(nullptr, Bytes(kBcmPatch, kBcmPatch + kBcmPatchSize));
  assert(port.progress.records == 508 && progressSignals == 63);
  std::puts("BCM4362A2 local HCD transfer passed (508 records)");
#endif
  std::puts("BCM4362A2 patch tests passed");
}
