// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../H4Pump.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <vector>

using namespace fydetab_bt;
using Bytes = std::vector<uint8_t>;

struct Port {
  Bytes input, output;
  unsigned cursor = 0, room = 0;
  bool fault = false;
  int tryReceive(uint8_t &b) {
    if (fault) return -1;
    if (cursor == input.size()) return 0;
    b = input[cursor++];
    return 1;
  }
  int trySend(uint8_t b) {
    if (!room) return 0;
    --room;
    output.push_back(b);
    return 1;
  }
};

struct Pipe {
  Bytes input, output;
  uint32_t cursor = 0, room = 0;
  uint32_t take(uint32_t gen, uint8_t *dst, uint32_t n) {
    assert(gen);
    auto size = std::min<uint32_t>(input.size() - cursor, n);
    std::copy_n(input.begin() + cursor, size, dst);
    cursor += size;
    return size;
  }
  uint32_t push(uint32_t gen, const uint8_t *p, uint32_t n) {
    assert(gen);
    n = std::min(n, room);
    output.insert(output.end(), p, p + n);
    room -= n;
    return n;
  }
};

static void event(Bytes &stream, uint8_t code, unsigned length, Bytes prefix) {
  assert(length <= 255 && prefix.size() <= length);
  stream.insert(stream.end(), {4, code, static_cast<uint8_t>(length)});
  stream.insert(stream.end(), prefix.begin(), prefix.end());
  stream.insert(stream.end(), length - prefix.size(), 0);
}

static void testEvents() {
  EventCounts c;
  Bytes stream;
  event(stream, 0x0f, 4, {0x0c, 1, 0x0d, 0x20}); // LE Create Connection rejected
  event(stream, 0x0f, 4, {0, 1, 0x05, 0x04});
  event(stream, 0x0e, 3, {1, 0, 0});  // flow control only
  event(stream, 0x03, 11, {0});      // Classic Connection Complete
  event(stream, 0x3e, 31, {0x0a, 0}); // LE Enhanced Connection Complete
  event(stream, 0x08, 4, {0, 1, 0, 1});
  event(stream, 0x08, 4, {0, 1, 0, 0});
  event(stream, 0x06, 3, {5});
  event(stream, 0x36, 7, {5});
  event(stream, 0x3e, 19, {1, 0x3e});
  for (uint8_t b : stream) c.observe(b);
  assert(c.events == 10 && c.errors == 1 && c.lastFailedOpcode == 0x200d && c.lastStatus == 0x0c);
  assert(c.connections == 2 && !c.auth && !c.paired && c.encrypted == 1);
  assert(c.linkErrors == 3 && c.lastLinkEvent == 0x3e && c.lastLinkStatus == 0x3e);
  // A cut stream or a malformed length must not count as successful pairing.
  stream.clear();
  event(stream, 0x36, 1, {0});
  event(stream, 0x3e, 2, {1, 0});
  event(stream, 0x06, 1, {0});
  event(stream, 0x36, 7, {0});
  for (size_t i = 0; i + 1 < stream.size(); ++i) c.observe(stream[i]);
  assert(c.connections == 2 && !c.paired && !c.auth);
  c.observe(stream.back());
  assert(c.paired == 1);

  // Classic Inquiry vs LE Advertising split + distinct failed opcode histogram + TX command tracking.
  EventCounts d;
  Bytes rx;
  event(rx, 0x0e, 4, {1, 0xe9, 0xfc, 1}); // 0xfce9 rejected
  event(rx, 0x0e, 4, {1, 0xe2, 0xfc, 1}); // 0xfce2 rejected
  event(rx, 0x0e, 4, {1, 0xe2, 0xfc, 1}); // 0xfce2 rejected again
  event(rx, 0x2f, 15, {1});               // Extended Inquiry Result (Classic)
  event(rx, 0x07, 10, {0});               // Remote Name Request Complete (OK)
  event(rx, 0x07, 10, {4});               // Remote Name Request Complete (Page Timeout)
  event(rx, 0x01, 1, {0});                // Inquiry Complete
  event(rx, 0x3e, 14, {0x02, 1});         // LE Advertising Report
  for (uint8_t b : rx) d.observe(b);
  assert(d.errors == 3 && d.failOps[0].opcode == 0xfce9 && d.failOps[0].count == 1);
  assert(d.failOps[1].opcode == 0xfce2 && d.failOps[1].count == 2);
  assert(d.inqRes == 1 && d.eir == 1 && d.inqDone == 1 && d.leAdv == 1 && d.discovery == 2);
  assert(d.rnrOk == 1 && d.rnrFail == 1);

  Bytes tx = {
    1, 0x01, 0x04, 5, 0x33, 0x8b, 0x9e, 8, 0, // HCI_Inquiry (0x0401)
    1, 0x19, 0x04, 2, 0, 0,                   // Remote_Name_Request (0x0419)
    1, 0x0c, 0x20, 2, 1, 0,                   // LE_Set_Scan_Enable (0x200c)
    1, 0x42, 0x20, 6, 1, 0, 0, 0, 0, 0,       // LE_Set_Extended_Scan_Enable (0x2042)
    1, 0x05, 0x04, 2, 0, 0,                   // Create_Connection (0x0405)
    2, 0x01, 0x00, 2, 0, 1, 0x01,             // ACL payload (len=2) with fake 0x01 byte inside
  };
  for (uint8_t b : tx) d.observeTx(b);
  assert(!d.txUnknown && !d.txType && d.inqCmd == 1 && d.rnrCmd == 1 && d.leScanCmd == 2 && d.connCmd == 1);
}

struct BurstIo {
  uint64_t us = 0;
  unsigned delays = 0;
  Port *dripPort = nullptr;
  Bytes dripTail;
  unsigned dripOnDelay = 0;
  uint64_t nowUs() { return us += 1; }
  void delayUs(unsigned d) {
    ++delays;
    us += d;
    if (dripPort && delays == dripOnDelay && !dripTail.empty()) {
      dripPort->input.insert(dripPort->input.end(), dripTail.begin(), dripTail.end());
      dripTail.clear();
    }
  }
};

static void testDrainBurst() {
  // 1. Multi-chunk 255-byte EIR train drains in a single turn with continuation poll.
  H4Pump pump{};
  Port uart;
  Pipe pipe;
  BurstIo io;
  Bytes eir1, eir2;
  event(eir1, 0x2f, 255, {1});
  event(eir2, 0x2f, 255, {1});
  uart.input = eir1;
  io.dripPort = &uart;
  io.dripTail = eir2;
  io.dripOnDelay = 2;
  pipe.room = 4096;
  assert(!pump.drain(uart, pipe, 1, io));
  assert(pipe.output.size() == eir1.size() + eir2.size());
  assert(pump.maxRxBurst == eir1.size() + eir2.size());
  assert(pump.counts.eir == 2 && pump.counts.inqRes == 2 && !pump.counts.unknownType);
  assert(io.delays == 2 + H4Pump::kRxContinuationPolls);

  // 2. Backpressure (Skywalk RX ring full) exits immediately without spinning delayUs.
  uart = {};
  pipe = {};
  io = {};
  uart.input.assign(64, 0x04);
  pipe.room = 0;
  assert(!pump.drain(uart, pipe, 2, io));
  assert(io.delays == 0 && pump.rxCount == 0 && pump.rxSize == 64);

  // 3. Continuous flood stops at kMaxBurstBytes so the worker yields cleanly.
  uart = {};
  pipe = {};
  io = {};
  for (int i = 0; i < 30; ++i) event(uart.input, 0x2f, 255, {1});
  pipe.room = 16384;
  assert(!pump.drain(uart, pipe, 3, io));
  assert(pump.rxCount >= H4Pump::kMaxBurstBytes && pump.rxCount < uart.input.size());
  assert(io.delays == 0);
}

int main() {
  testEvents();
  testDrainBurst();
  H4Pump pump{};
  Port uart;
  Pipe pipe;
  // Header fragments, ACL/SCO/ISO with embedded event-looking bytes and
  // actual classic/LE events. No pairing data or addresses required.
  Bytes stream = {2,1,0,4,0,4,0x36,1,0, 3,1,0,4,4,0x36,1,0,
                  5,0,0,4,0x40,4,0x36,1,0};
  event(stream, 0x36, 7, {0});
  event(stream, 0x06, 3, {0});
  event(stream, 0x3e, 26, {0x0d, 1});
  event(stream, 0x3e, 19, {1, 0});
  event(stream, 0x0e, 4, {1, 3, 12, 1});
  for (int i = 0; i < 47; ++i) {
    uart.input.insert(uart.input.end(), stream.begin(), stream.end());
    pipe.input.insert(pipe.input.end(), {1,3,12,0, 1,1,16,0});
  }
  for (unsigned i = 0; i < 5000; ++i) {
    uart.room = i % 3;
    pipe.room = i % 5;
    assert(!pump.step(uart,pipe,8));
  }
  assert(pipe.input == uart.output && uart.input == pipe.output);
  const auto &c = pump.counts;
  assert(!c.unknownType && !c.type && c.events == 235 && c.connections == 47);
  assert(c.discovery == 47 && c.auth == 47 && c.paired == 47);
  assert(c.errors == 47 && c.lastFailedOpcode == 0xc03 && c.lastStatus == 1);
  // Disconnect while bytes are outstanding on both sides. An immediate
  // reopen without a zero-generation poll must drop both stale suffixes.
  uart = {};
  pipe = {};
  uart.input = {4, 14};
  pipe.input = {1, 3};
  assert(!pump.step(uart,pipe,8) && pump.txSize == 2 && pump.rxSize == 2);
  uart.room = pipe.room = 8;
  assert(!pump.step(uart,pipe,9));
  assert(uart.output.empty() && pipe.output.empty() && !pump.counts.events);
  uart.fault = true;
  assert(!pump.step(uart,pipe,0));
  assert(pump.step(uart,pipe,10));
  std::puts("H4 pump: byte-transparent backpressure, event counters, reconnect passed");
}
