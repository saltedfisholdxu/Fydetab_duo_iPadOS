// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../BcmAddress.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace fydetab_bt;
using Address = std::array<uint8_t, 6>;
using Bytes = std::vector<uint8_t>;

// Synthetic network-order identities. H4 events and packets below use
// controller byte order.
constexpr Address wifi = {0x10, 1, 2, 3, 4, 5};
constexpr Address derived = {0x12, 1, 2, 3, 4, 5};
constexpr Address factory = {0x14, 2, 3, 4, 5, 6};
constexpr Address empty = {};
constexpr Address placeholders[] = {
  empty, {255, 255, 255, 255, 255, 255}, {0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa},
  {0x43, 0x62, 0xa2, 1, 2, 3}, {0, 0x90, 0x4c, 1, 2, 3},
  {0x00, 0x20, 0x70, 0x02, 0xa0, 0}, {0x20, 0x70, 0x02, 0xa0, 0, 0},
  {0x20, 0x76, 0xa0, 0, 0x56, 0x79},
};
const Bytes readCommand = {1, 9, 16, 0};
const Bytes writeReply = {4, 14, 4, 1, 1, 0xfc, 0};
const Bytes transaction = {1, 9, 16, 0, 1, 1, 0xfc, 6, 5, 4, 3, 2, 1, 0x12, 1, 9, 16, 0};

struct FakePort {
  Bytes tx, rx;
  size_t pos = 0;
  Report report{};

  FakePort() {
    report.version = {11, 0x1234, 11, 15, 0x1111};
    report.hasBdAddr = true; // Force a re-read even with a cached ROM value.
    report.bdAddr[0] = 1;
  }
  uint64_t nowUs() { return 0; }
  bool send(uint8_t b, uint64_t) {
    tx.push_back(b);
    return true;
  }
  bool receive(uint8_t &b, uint64_t) {
    if (pos == rx.size()) return false;
    b = rx[pos++];
    return true;
  }
  void reply(const Address &value) {
    rx.insert(rx.end(), {4, 14, 10, 1, 9, 16, 0});
    rx.insert(rx.end(), value.rbegin(), value.rend());
  }
  void written() { rx.insert(rx.end(), writeReply.begin(), writeReply.end()); }
  void run(const uint8_t *source, const char *failure, const Bytes &expected) {
    const char *error = prepareAddress(*this, report, source);
    assert(failure ? error && !std::strcmp(error, failure) : !error);
    assert(report.hasBdAddr == !failure && tx == expected && pos == rx.size());
  }
  void verify(const Address &value) {
    for (unsigned i = 0; i < 6; ++i) assert(report.bdAddr[i] == value[5 - i]);
  }
};

static void fallback(const Address &original) {
  FakePort port;
  port.reply(original);
  port.written();
  port.reply(derived);
  port.run(wifi.data(), nullptr, transaction);
  port.verify(derived);
}

int main() {
  for (const auto &valid : {factory, derived}) {
    FakePort port;
    port.reply(valid);
    port.run(wifi.data(), nullptr, readCommand);
    port.verify(valid);
  }
  {
    FakePort port;
    port.reply(factory);
    port.run(nullptr, nullptr, readCommand);
    port.verify(factory);
  }
  fallback(wifi);
  for (const auto &invalid : placeholders) {
    fallback(invalid);
    FakePort port;
    port.reply(empty);
    port.run(invalid.data(), "bdaddr-no-source", readCommand);
  }
  {
    FakePort port;
    port.reply(empty);
    port.run(nullptr, "bdaddr-no-source", readCommand);
  }
  {
    FakePort port;
    port.reply(empty);
    port.run(derived.data(), "bdaddr-no-source", readCommand);
  }
  {
    FakePort port;
    port.reply(empty);
    const Address rare = {0xa8, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa};
    port.run(rare.data(), "bdaddr-derived-invalid", readCommand);
  }
  {
    FakePort port;
    port.report.version.subversion = 1;
    port.run(wifi.data(), "bdaddr-wrong-rom", {});
  }
  {
    FakePort port;
    port.run(wifi.data(), "rx-failed", readCommand);
  }
  {
    FakePort port;
    port.reply(empty);
    port.written();
    port.rx.back() = 12;
    port.run(wifi.data(), "command-failed", Bytes(transaction.begin(), transaction.end() - 4));
  }
  {
    FakePort port;
    port.reply(empty);
    port.written();
    port.run(wifi.data(), "rx-failed", transaction);
  }
  {
    FakePort port;
    port.reply(empty);
    port.written();
    port.reply(factory);
    port.run(wifi.data(), "bdaddr-readback", transaction);
  }
  std::puts("BCM4362A2 address tests passed");
}
