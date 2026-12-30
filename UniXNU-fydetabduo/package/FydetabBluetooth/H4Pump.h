// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

namespace fydetab_bt {

// Observe only event types, counts, opcodes, status and discovery settings, never addresses,
// link keys, PINs, advertisement contents, ACL, SCO or ISO payloads. This
// parser is diagnostic only. The pipe always carries the unmodified H4 stream.
struct FailedOp {
  uint16_t opcode = 0;
  uint8_t status = 0;
  uint32_t count = 0;
};

struct EventCounts {
  static constexpr unsigned kMaxFailedOps = 6;
  uint32_t events = 0, discovery = 0, connections = 0, auth = 0, paired = 0, errors = 0;
  uint32_t encrypted = 0, linkErrors = 0;
  // Session totals. Requested settings do not imply controller acceptance.
  uint32_t inqCmd = 0, inqRes = 0, inqDone = 0, eir = 0;
  uint32_t inqAccepted = 0, inqRejected = 0, inqDoneFail = 0;
  uint32_t inqCancel = 0, inqCancelOK = 0, inqCancelFail = 0;
  uint32_t inqRequestMs = 0;
  uint8_t inqMaxResponses = 0;
  uint32_t rnrCmd = 0, rnrOk = 0, rnrFail = 0;
  uint32_t leScanCmd = 0, leAdv = 0, connCmd = 0;
  uint32_t leOn = 0, leOff = 0;
  uint8_t leDup = 0;
  FailedOp failOps[kMaxFailedOps] = {};
  uint16_t lastFailedOpcode = 0;
  uint8_t lastStatus = 0, lastLinkEvent = 0, lastLinkStatus = 0;
  bool unknownType = false;
  uint8_t type = 0, hdr = 0, event = 0, sub = 0, status = 0;
  uint16_t opcode = 0;
  uint32_t size = 0, seen = 0;
  // Independent TX H4 parser state (host -> controller).
  bool txUnknown = false;
  uint8_t txType = 0, txHdr = 0;
  uint16_t txOpcode = 0;
  uint32_t txSize = 0, txSeen = 0;
  uint8_t txInquiryLength = 0, txScanEnable = 0, txScanDup = 0;

  // The controller can reject asynchronous HCI commands via Command Status
  // without a subsequent Command Complete. Their byte layouts differ.
  void commandResult(uint8_t code) {
    // Inquiry is asynchronous (Command Status). A successful Inquiry Cancel
    // ends it via Command Complete without an Inquiry Complete event.
    if (event == 0x0f && opcode == 0x0401) {
      if (code) ++inqRejected;
      else ++inqAccepted;
    } else if (event == 0x0e && size == 4 && opcode == 0x0402) {
      if (code) ++inqCancelFail;
      else ++inqCancelOK;
    }
    if (code) {
      ++errors;
      lastFailedOpcode = opcode;
      lastStatus = code;
      for (auto &slot : failOps) {
        if (slot.count && slot.opcode == opcode && slot.status == code) {
          ++slot.count;
          return;
        }
        if (!slot.count) {
          slot.opcode = opcode;
          slot.status = code;
          slot.count = 1;
          return;
        }
      }
    }
  }

  void linkResult(uint32_t &success, bool enabled = true) {
    if (status) {
      ++linkErrors;
      lastLinkEvent = event;
      lastLinkStatus = status;
    } else if (enabled) {
      ++success;
    }
  }

  void observeEvent(uint8_t b) {
    const bool end = seen + 1 == size;
    if (end) ++events;
    if (event == 0x0e && size >= 4) {
      if (seen == 1) opcode = b;
      if (seen == 2) opcode |= uint16_t(b) << 8;
      if (seen == 3) status = b;
      if (end) commandResult(status);
    } else if (event == 0x0f && size == 4) {
      if (!seen) status = b;
      if (seen == 2) opcode = b;
      if (end) {
        opcode |= uint16_t(b) << 8;
        commandResult(status);
      }
    } else if (event == 0x01 && size == 1) {
      ++inqDone;
      if (b) ++inqDoneFail;
    } else if (event == 0x3e) { // LE Meta, the first byte is a subevent.
      if (!seen) sub = b;
      if ((sub == 1 && size == 19) || (sub == 0x0a && size == 31)) {
        if (seen == 1) status = b;
        if (end) linkResult(connections);
      } else if ((sub == 2 || sub == 0x0d) && size >= 2) {
        if (seen == 1) status = b; // Number of reports
        if (end && status) {
          ++leAdv;
          ++discovery;
        }
      }
    } else if ((event == 3 && size == 11) || (event == 6 && size == 3) ||
               (event == 8 && size == 4) || (event == 0x36 && size == 7)) {
      if (!seen) status = b;
      if (!end) return;
      if (event == 3) linkResult(connections);
      if (event == 6) linkResult(auth);
      if (event == 8) linkResult(encrypted, b != 0); // Encryption Change v1
      if (event == 0x36) linkResult(paired);        // Classic Simple Pairing Complete
    } else if (event == 0x07 && size >= 7) { // Remote Name Request Complete
      if (!seen) status = b;
      if (end) {
        if (status) ++rnrFail;
        else ++rnrOk;
      }
    } else if (event == 2 || event == 0x22 || event == 0x2f) {
      if (!seen) status = b; // Number of inquiry responses
      if (end && status) {
        ++inqRes;
        if (event == 0x2f) ++eir;
        ++discovery;
      }
    }
  }

  void observe(uint8_t b) {
    if (unknownType) return;
    if (!type) {
      if (b < 2 || b > 5) { unknownType = true; return; }
      type = b;
      hdr = type == 4 ? 2 : type == 3 ? 3 : 4;
      size = seen = 0;
      return;
    }
    if (hdr) {
      if (type == 4 && hdr == 2) event = b;
      if (type == 2 || type == 5) {
        if (hdr == 2) size = b;
        if (hdr == 1) size |= uint32_t(type == 5 ? b & 0x3f : b) << 8;
      } else if (hdr == 1) size = b;
      if (!--hdr && !size) type = 0;
      return;
    }
    if (type == 4) observeEvent(b);
    if (++seen == size) type = 0;
  }

  void observeTx(uint8_t b) {
    if (txUnknown) return;
    if (!txType) {
      if (b < 1 || b > 5) { txUnknown = true; return; }
      txType = b;
      txHdr = (txType == 1 || txType == 3) ? 3 : (txType == 4 ? 2 : 4);
      txOpcode = 0;
      txSize = txSeen = 0;
      return;
    }
    if (txHdr) {
      if (txType == 1) {
        if (txHdr == 3) txOpcode = b;
        else if (txHdr == 2) txOpcode |= uint16_t(b) << 8;
        else txSize = b;
      } else if (txType == 2 || txType == 5) {
        if (txHdr == 2) txSize = b;
        if (txHdr == 1) txSize |= uint32_t(txType == 5 ? b & 0x3f : b) << 8;
      } else if (txHdr == 1) {
        txSize = b;
      }
      if (!--txHdr) {
        if (txType == 1) {
          if (txOpcode == 0x0402 && !txSize) ++inqCancel;
          else if (txOpcode == 0x0419) ++rnrCmd;
          else if (txOpcode == 0x0405 || txOpcode == 0x200d || txOpcode == 0x2043) ++connCmd;
        }
        if (!txSize) txType = 0;
      }
      return;
    }
    // Commit settings only after the entire command reached the UART.
    if (txType == 1 && txOpcode == 0x0401 && txSize == 5) {
      if (txSeen == 3) txInquiryLength = b;
      if (txSeen == 4) {
        ++inqCmd;
        inqRequestMs = 1280u * txInquiryLength;
        inqMaxResponses = b;
      }
    } else if (txType == 1 && ((txOpcode == 0x200c && txSize == 2) ||
                               (txOpcode == 0x2042 && txSize == 6))) {
      if (!txSeen) txScanEnable = b;
      if (txSeen == 1) txScanDup = b;
      if (txSeen + 1 == txSize) {
        ++leScanCmd;
        if (txScanEnable == 0) ++leOff;
        if (txScanEnable == 1) {
          ++leOn;
          leDup = txScanDup;
        }
      }
    }
    if (++txSeen == txSize) txType = 0;
  }
};

// Exactly one worker owns both directions. Keep unaccepted suffixes across
// polls, and never carry a previous owner's bytes into a reopened channel.
struct H4Pump {
  static constexpr uint32_t kMaxBurstBytes = 4096;
  static constexpr uint64_t kMaxBurstUs = 4000;
  static constexpr unsigned kRxContinuationPolls = 4;
  static constexpr unsigned kRxContinuationDelayUs = 25;

  uint32_t session = 0, txCount = 0, rxCount = 0, maxRxBurst = 0;
  uint32_t txAt = 0, txSize = 0, rxAt = 0, rxSize = 0;
  uint8_t tx[256] = {}, rx[256] = {};
  EventCounts counts;
  unsigned reportedSteps = 0;

  // Sample the first occurrence of each event after a drain. Counters are
  // cumulative within a generation, so this adds at most nine reports.
  bool inquiryChanged() {
    const auto &c = counts;
    unsigned steps = (c.inqCmd != 0) + (c.inqAccepted != 0) + (c.inqRejected != 0) +
                     (c.inqCancel != 0) + (c.inqCancelOK != 0) + (c.inqCancelFail != 0) +
                     (c.inqRes != 0) + (c.inqDone != 0) + (c.inqDoneFail != 0);
    if (steps <= reportedSteps) return false;
    reportedSteps = steps;
    return true;
  }

  template <class Port, class Pipe>
  const char *step(Port &uart, Pipe &pipe, uint32_t generation) {
    if (session != generation) {
      *this = {};
      session = generation;
    }
    if (!session) return nullptr;
    if (rxAt == rxSize) {
      rxSize = rxAt = 0;
      while (rxSize < sizeof(rx)) {
        uint8_t b = 0;
        int result = uart.tryReceive(b);
        if (result < 0) return "h4-line";
        if (!result) break;
        counts.observe(b);
        rx[rxSize++] = b;
      }
    }
    if (rxAt < rxSize) {
      uint32_t n = pipe.push(session, rx + rxAt, rxSize - rxAt);
      if (n > rxSize - rxAt) return "h4-rx-size";
      rxAt += n;
      rxCount += n;
    }
    if (txAt == txSize) {
      txAt = 0;
      txSize = pipe.take(session, tx, sizeof(tx));
      if (txSize > sizeof(tx)) return "h4-tx-size";
    }
    while (txAt < txSize) {
      int result = uart.trySend(tx[txAt]);
      if (result < 0) return "h4-tx";
      if (!result) break;
      counts.observeTx(tx[txAt]);
      ++txAt;
      ++txCount;
    }
    return nullptr;
  }

  // Drain multi-chunk H4 bursts (e.g. 255-byte EIR and BLE adv trains at
  // 1.5 Mbaud) within a bounded byte/time budget before yielding, while
  // exiting immediately on Skywalk/UART backpressure without spinning.
  template <class Port, class Pipe, class Io>
  const char *drain(Port &uart, Pipe &pipe, uint32_t generation, Io &io) {
    const uint64_t start = io.nowUs();
    uint32_t turnRx = 0, turnTotal = 0;
    unsigned idleRxPolls = 0;
    for (;;) {
      const uint32_t rxBefore = rxCount, txBefore = txCount;
      if (const char *err = step(uart, pipe, generation)) return err;
      if (!session) break;
      const uint32_t rxMoved = rxCount - rxBefore;
      const uint32_t txMoved = txCount - txBefore;
      turnRx += rxMoved;
      turnTotal += rxMoved + txMoved;
      if (turnTotal >= kMaxBurstBytes || io.nowUs() - start >= kMaxBurstUs) break;
      if (rxMoved || txMoved) {
        idleRxPolls = 0;
        continue;
      }
      // If we just drained RX bytes and Skywalk has room, briefly wait for
      // in-flight bytes at 1.5 Mbaud (~6.7 us/byte) to finish the packet.
      if (turnRx && rxAt == rxSize && idleRxPolls < kRxContinuationPolls) {
        ++idleRxPolls;
        io.delayUs(kRxContinuationDelayUs);
        continue;
      }
      break;
    }
    if (turnRx > maxRxBurst) maxRxBurst = turnRx;
    return nullptr;
  }
};

} // namespace fydetab_bt
