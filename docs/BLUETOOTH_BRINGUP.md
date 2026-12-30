# AP6275P Bluetooth on Fydetab Duo

**Pairing, authentication, SSP and link encryption verified on hardware (`boot-73`) on iPadOS 17.7.11 (21H461).** Choose **#2, iPadOS (GUI + Log)**
(`fydetab-bt=2`) for resident H4 transport to the stock `bluetoothd`.

## Real-hardware bring-up milestones & pitfalls (`boot-65` → `boot-73`)

1. **`kern.hv_vmm_present=1` locked `bluetoothd` into VM stack (`boot-65` → `boot-69`)**:
   - The board ADT sets `/defaults/vmm-present = 1` for AMFI, Sandbox and `watchdogd`, but 21H461 `/usr/sbin/bluetoothd` queries `sysctlbyname("kern.hv_vmm_present")` in 4 places and locks `powerState = 3` (`CBStackControllerVMStack`), never launching `BlueTool` or opening `UART.SK`.
   - Fixed via [`fydetab-bt-vmm-hide.patch`](../UniXNU-fydetabduo/patches/xnu/fydetab-bt-vmm-hide.patch) (hides `kern.hv_vmm_present` from `bluetoothd` only when `fydetab-bt=2`, `+0 B` boot-args) and `fydetab_sk_resetting()` in [`UartSkywalk.c`](../UniXNU-fydetabduo/package/FydetabBluetooth/UartSkywalk.c) to prevent reconnect races while PatchRAM reloads.
2. **DW APB UART9 `FCR=7` + Auto-RTS 300× RX throttle (`boot-72` → `boot-73`)**:
   - Writing `FCR=7` (`RT=00` = 1-byte RX trigger on the 64-byte FIFO) with `MCR=0x22` Auto-RTS deasserted `RTSn` after every single RX byte; combined with `IOSleep(1)` polling, 1.5 Mbaud throughput collapsed to `~500 B/s` (`4,039 ms` PatchRAM, ~500 ms per 255-byte Classic EIR), starving nearby Classic inquiry responses.
   - Fixed in [`Uart9Probe.h`](../UniXNU-fydetabduo/package/FydetabBluetooth/Uart9Probe.h) (`FCR=0x87`, 32-byte RX trigger + brief `16×25 µs` polling before `sleepMs(1)`) and [`H4Pump.h`](../UniXNU-fydetabduo/package/FydetabBluetooth/H4Pump.h) (`H4Pump::drain()` bounded 4096 B / 4 ms burst drain with `4×25 µs` continuation polls and zero-spin backpressure exit).
3. **`boot-73` verified hardware evidence**:
   - PatchRAM download dropped from `4,039 ms` to **`1,391 ms`** (`508` records, `BCM4362A2 rev=3f9 sub=1111`, `1500000` baud).
   - `UART.SK` session transferred `tx=13,658 B`, `rx=508,948 B` (`maxRx=305`, `rx_dropped=0`, `lostSync=0`), discovered `24` Classic EIRs + `12,336` LE advertisements, and completed phone pairing & encrypted link setup (**`links=1 auth=1 ssp=1 encrypted=1 failures=0`**).
   - **First inquiry remains unresolved.** From lines 2990 to 4848 of `boot-73`, the LE advertising event count rose by 10,958 with one Classic inquiry counted and no result. By line 4994, the count reached two and the first EIR appeared. At line 8404 there were 14 inquiry commands, six completions and 24 EIR events. The old counters missed cancellations. They cannot establish that dense LE traffic or the vendor command failures caused the delay.

### Discovery and audio checks

The short accidental startup `boot-80` selected Bluetooth and VENC. Lines 516–517 confirm 508 patch records in 1,393 ms and line 1033 shows the channel connection. At lines 1089–1090, both `inqCmd` and `leScanCmd` were zero. The two vendor command failures in that sample do not measure discovery latency. Exclude this boot from the [microphone comparison](PDM_MICROPHONE.md#boot-79-evidence).

The new `inquiry` line separates complete requests sent to the UART, Command Status acceptance/rejection, cancel requests, successful/failed cancellation, and Inquiry Complete events (including failures). A successful cancellation can end a query without a completion event. `reqMs` and `maxResp` describe the last request. `leOn`, `leOff` and `leDup` describe requested scan settings. Check `txLost` and `lostSync` before using these counters. The H4 pump forwards the original traffic without modifying scan parameters or retrying vendor commands.

The worker records the first occurrence of each discovery event after a drain, adding at most nine snapshots per session. `upMs` is the sampling time in milliseconds since boot. Multiple events can arrive in one drain. Use a sample with `sent=1` to identify a first-round outcome. Later cumulative counts alone cannot assign an outcome to that round. A new channel starts its own five-second reporting timer.

For a timing comparison, make the same phone discoverable before entering Bluetooth settings and note the time to the first visible result. Compare this interval with the first Classic result. In the log analyzer, `final` marks discovery totals sampled after shutdown and transport disconnect. On `boot-73` the last running sample had 13 commands and 22 EIRs, and the final sample had 14 and 24.

Pairing is separate from audio. The same `BTAudioHALPlugin` fixup was applied in both `boot-64` and `boot-73`. Loading the plug-in alone cannot establish the active audio route. After the built-in microphone comparison, test selecting an audio accessory, playing a short sound through it and returning to the speaker after disconnecting it.

On `boot-64`, the 878-byte arguments at line 537 matched entry 1 exactly.
That entry selected neither the worker nor the BlueTool overlay. The
unavailable control in that boot tells us nothing about mode 2. The new
menu labels entry 1 **iPadOS (BT Off)**. Verify the early kernel line
`fydetab: profile bt=2 trace=1 venc=1` in the next log. A launchd line can
lose its final options when the console truncates it.

| Boot argument | Entry | Behavior |
| --- | --- | --- |
| `fydetab-bt=2` | `xnu-gui-log` (#2) | Resident UART9 worker, RAM patch, address verification, UART.SK and board BlueTool bootstrap. |
| `fydetab-bt=1` | Optional `iPadOS (BT UART Test)` | Wait five seconds, reset, read version, attempt to read the address, then shut down Bluetooth and release UART9. |
| Absent | Other iPadOS entries | No Bluetooth worker or BlueTool overlay. |

## Why the Settings row can disappear

The following checks use the original 21H461 arm64 system and its matching
shared cache. Addresses are unslid. No Settings or MobileGestalt changes
are needed to run this check.

- `PreferencesUI.framework/Settings.plist` lists `bluetooth` under
  `requiredCapabilities` for `BluetoothSettings`. In `Preferences`,
  `-[PSCapabilityManager hasCapabilities:]` calls `capabilityAnswer:`
  at `0x1a72c7ec4`. The latter checks for a known question and can call
  `MGCopyAnswer` via the branch at `0x1a72c8028`.
- In `libMobileGestalt.dylib`, the question used by
  `_MobileGestalt_get_bluetoothCapability` at `0x1a023ab4c` maps to
  the handler at `0x1a0226750`. It requires CFData of at least six bytes
  with a nonzero byte among the first six. On a regular boot the lookup
  at `0x1a021d1fc` first reads `IODeviceTree:/chosen`,
  `mac-address-bluetooth0`. A missing property takes a fallback path.
- [The board driver](../UniXNU-fydetabduo/package/FydetabBluetooth/FydetabBluetooth.cpp)
  publishes the six-byte value after controller initialization and address
  verification. `UART9 H4 ready` follows publication. If Settings is still
  missing at that point, compare prelaunch timing with the first daemon
  connection before attributing the problem to UART9. A visible row alone
  does not confirm discovery or pairing.

## Required firmware

The [board's AP6275P package](https://github.com/Linux-for-Fydetab-Duo/imagebuild/blob/e296777a7e2bae18e6faeb78c27761bf6c9a135e/pkgbuilds/ap6275p-firmware/PKGBUILD)
selects `ap6275p/BCM4362A2.hcd` from Joshua-Riek/firmware. This port pins
[commit 3413a3e6](https://github.com/Joshua-Riek/firmware/blob/3413a3e6912fe7b34887d474f4b6fb7bbf1e37b2/ap6275p/BCM4362A2.hcd).
The [board startup script](https://github.com/Linux-for-Fydetab-Duo/imagebuild/blob/e296777a7e2bae18e6faeb78c27761bf6c9a135e/pkgbuilds/fydetabduo-post-install/bluetooth-fix)
also specifies this HCD on `/dev/ttyS9`. Wi-Fi uses separate PCIe firmware.

Place an authorized copy in `.cache/firmware/BCM4362A2.hcd` at the repository
root, or set `FYDETAB_FW_DIR` to its directory. The board recipe lists the
license as unknown. Keep the HCD and generated include out of Git.

- Size is 80,602 bytes. SHA-256 is `18901a5bef1d418b6895e92d0afae36234f4160b237465dfca3d75e9844e93ef`.
- The embedded label includes `BCM43752A2 UART 37.4MHz Ampak AP6398` and
  version `1012.1017`. **AP6398 differs from the AP6275P board designation.**
  The board recipe and hash identify the input. Radio compatibility still
  needs a hardware test. Record both ROM and patched revisions.
- The kernel requires Broadcom manufacturer `0x000f` and UART subversion
  `0x1111` before and after download, following the
  [Linux BCM4362A2 mapping](https://github.com/torvalds/linux/blob/v6.12/drivers/bluetooth/btbcm.c).
  A mismatch stops initialization.

## Build and package

Run from the repository root with the [normal build prerequisites](../README.md#build-instructions).
All menu entries share a kernel and addon, so the HCD and bootstrap are
required even when preparing the optional ROM diagnostic.

1. In the configured Linux build environment, run
   `UniXNU-fydetabduo/scripts/build-fydetabduo-kernel.sh`.
   It stages the local HCD. The board archive step invokes
   `build-bluetooth-firmware.py --require` to validate the hash and record
   layout and generate `tree/build/fydetab-bluetooth/bluetooth_fw.inc`.
2. On macOS with the `unixnu-build` OrbStack VM, run
   `python3 UniXNU-fydetabduo/scripts/build-fydetabduo-audio-hal.py` to
   build the GPU/audio base and invoke the Bluetooth builder. With a current
   `NativeMaliMetal.addon` and matching three-binary `owner-mali-trust.bundle`,
   run just the Bluetooth step instead.

   ```sh
   python3 UniXNU-fydetabduo/scripts/build-bluetooth-bootstrap.py
   ```

   The builder uses Clang 20 and the iPhoneOS 16.5 SDK under `MESA_BUILD`.
   On macOS it runs Clang through `orb`. Inside the Linux build VM the
   plug-in build already has the toolchain and invokes Clang directly.
   It verifies the three base executables, builds the board's `BlueTool` for
   arm64 iOS 17, writes `board.addon`, `owner.bundle` and `BlueTool` to
   `FYDETAB_BT_OUT` (default `/Volumes/UnixnuWork/bluetooth-out`), and
   updates `board.toml` with the four-binary bundle digest.
3. On macOS, run `UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh`.
   Gate 1b checks the single Bluetooth overlay entry, all four owner hashes
   and kernel markers. Gate 3 checks the Bluetooth ADT properties. Gate 4
   checks the menu arguments. Append `--publish` to refresh the LAN images
   after verification.

To add the ROM-only diagnostic to the shared diagnostic slot, use
`FYDETAB_DIAG=uart9 UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh`
in step 3. This leaves #2 in mode 2. Select the diagnostic by title and
look for `fydetab-bt: probe` and `addressRead` or a failure with an opcode.

## On-device pairing test

1. On an existing dual-boot microSD installation, update **only the ESP**
   using the trusted LAN server's `/esp` helper. Keep both Data volumes.
   Boot **iPadOS (GUI + Log)** and confirm Wi-Fi traffic before testing.
2. Open **Settings → Bluetooth**. Turn Bluetooth on and put a known test
   keyboard or mouse into pairing mode. Record whether the switch stays on,
   whether the accessory appears and whether iPadOS completes pairing.
   Enter any displayed code directly on the accessory.
3. Verify typing or pointer movement. Toggle Bluetooth off and back on in
   Settings and verify reconnection and input. Check Wi-Fi traffic again.
   Test lock/wake separately, then reboot into the same entry to check
   whether the pairing persists. Bluetooth audio needs a separate test.
4. Shut down and return to FydeOS. Upload the boot with the same LAN
   server's `/log` helper, or `/logs` for the last two boots. Report the
   boot number and last successful step. Redact device identifiers, network
   names and pairing data before sharing excerpts.

**Power limitation.** The board's `deepsleep` reply reports readiness only.
The resident worker keeps device wake asserted and can reinitialize the
controller after a channel closes. A Settings toggle or a blank display
does not establish radio power-off, low-power sleep or wake-on-Bluetooth.

## Read the kernel log

Filter for `fydetab-bt:`. Mode 2 starts the controller worker during BSD
initialization, after starting the separate Wi-Fi worker. Prelaunch waits
for the controller and its published address before the native daemon can
perform its first lookup. A worker error or success wakes the waiter
immediately. Five seconds without progress ends the wait. Completed stages
and every eight acknowledged HCD records renew that interval. Spurious
wakeups and failed commands do not renew it. The absolute limit is 24
seconds from worker dispatch, including time already spent mounting volumes.

The maximum command and delay budgets total 23.863 seconds before scheduling
and registration overhead. With BT_EN initially high, ROM startup uses up
to 4.323 seconds, including
one silent-reset retry. Patch transfer allows 15 seconds to start the final
record, 300 ms to finish it and 820 ms for reboot and verification. Runtime
baud setup allows 520 ms, Wi-Fi address lookup 2 seconds of polling, and
address verification up to three 300 ms commands. These are upper bounds
on requested waits. The watchdog and Wi-Fi workers run independently of
the prelaunch caller. A timeout lets boot continue and
leaves the controller pending. The overlay can still mount, and a later
readiness query can wait up to 20 seconds.

| Checkpoint | Evidence and interpretation |
| --- | --- |
| Timing | `init stage=` reports durations for ROM, patch, baud, Wi-Fi and address setup. A usable controller address can allow startup even when Wi-Fi is unavailable. `prelaunch` reports time spent waiting (`wait_ms`) and time since dispatch (`age_ms`). Status 60 means the deadline expired. Check whether H4 readiness arrived later. |
| Clock and ROM | `HYM8563 CLKOUT 32768-inherited` or `32768-enabled`, then `ROM manufacturer=0xf sub=0x1111`. Inspect `off_ms`, `reset`, `tx`, `rx`, `lsr` and both MSR samples on failure. |
| Firmware and address | `patch records=508` with `status=ok`, then `UART9 H4 ready speed=1500000 address=verified`. This confirms controller initialization only. |
| Board bootstrap | `bootstrap overlay verified=1 stage=5 status=0 controller=0` shows that the controller was ready at prelaunch and both paths were visible. `bootstrap status=0 wait=0` indicates a successful readiness query. |
| Native daemon | Look for `sk connect`, `sk channel spec buf=1024 slots=63/63` with `error=0`, a nonzero `channel generation`, and increasing `tx` and `rx` in the same `sk session`. If present, `sk TIOCSETA` should say `accepted`. |
| Discovery and pairing | `discovery` counts inquiry and LE advertising events. `links` counts successful connections. `auth` and `ssp` track authentication and Classic Simple Pairing events. BLE pairing may leave `ssp` at zero. `encrypted` counts successful Encryption Change v1 events that enable encryption. Confirm actual input and reconnection separately. |
| Faults | On `sk session`, `failures` counts rejected commands in Command Status and Command Complete events. On `link session`, it counts connection, authentication, pairing and encryption failures. Check the last status, `lostSync`, `rx_dropped` at disconnect and repeated daemon exits. Each counter is cumulative for one H4 session, except the lifetime drop count. |

A reset timeout occurs before the firmware download. Check CLKOUT, UART9
pin ownership, CTS and RX activity first. For `hcd-*` errors inspect the
ROM match, baud transition and completed record count. For `bdaddr-*`
errors check the controller address readback and Wi-Fi identity availability.
For `sk-*` errors check registration, publication and the daemon handshake.

For a local summary with line numbers, run
`python3 -B UniXNU-fydetabduo/scripts/analyze-peripheral-log.py .cache/hw-logs/latest.log`.
The [analyzer](../UniXNU-fydetabduo/scripts/analyze-peripheral-log.py)
uses the early kernel profile when present. For older builds it accepts
explicit launchd options and checks the complete base arguments before
inferring that options are off. It leaves out device addresses, crash
descriptions and stack addresses. Exit and Mali events after shutdown begins
are excluded. A panic anywhere in the log remains visible.

Boots 59, 60 and 62 had a cold UART with BT_EN configured as an input
reading high. The last transmit poll saw CTS asserted (`msr=0x10`).
Those logs lacked byte counts, so they cannot distinguish silence from a
partial reply. New failure records include the last transmit poll and
`live_msr`, sampled immediately before power-down in decimal. Bit 4 is CTS.
A value of `-1` means the driver never took ownership of the pins.

## Board implementation

See the [hardware index](hw-index/devices.md) and [UART9 driver](../UniXNU-fydetabduo/package/FydetabBluetooth/Uart9Probe.h).

- UART9 M2 at `0xfebc0000` uses polled 32-bit registers, 8N1 and RTS/CTS.
  A 24 MHz source gives nominal 115,200 baud with divisor 13 and 1.5 Mbaud
  with divisor 1. GPIO3 D2/D3 are RTSn/CTSn without pulls. D4/D5 are RX/TX
  with pull-ups. The driver checks the mux, reset, clock gates, UART state
  and divisor before claiming the port.
- Both UART modes check the shared HYM8563 clock output, enabling 32,768 Hz
  only when disabled. An existing rate is preserved. If BT enable (GPIO0 D4)
  reads high at entry, the driver holds it low for two seconds to match
  the board startup script. A low initial level retains the 50 ms delay.
  Device wake (GPIO0 C6) stays asserted. After enabling the radio the driver
  waits 20 ms, asserts UART RTSn for 100 ms and waits one second after
  restoring automatic flow control. Host wake (GPIO0 C5), Wi-Fi enable
  (GPIO0 C7) and PCIe reset (GPIO3 D1) are left alone.
- After successful GPIO takeover, closing the UART leaves D4 driven low
  and verifies that level after restoring C6. Reverting D4 to its original
  input direction allowed the pull-up to power the radio back on in the
  boot-62 host replay. The effect on the first HCI Reset is still unknown.
- Reset and Read Local Version run at 115,200 baud. Each initialization
  command has a 300 ms deadline. Only complete silence after a fully sent
  reset with clean line status permits one retry. Mode 2 checks the HCD
  address ranges, switches to 1.5 Mbaud, sends the mini-driver command and
  checks 507 RAM writes and the final launch. It resets and reads back the
  version at 115,200 before switching to 1.5 Mbaud for runtime.
- The worker preserves a usable, nonconflicting Bluetooth address. For a
  placeholder or collision it requires a valid globally administered Wi-Fi
  address from the Wi-Fi driver or `/chosen`, sets its local bit, writes the
  result to volatile controller state and verifies the readback. The Bluetooth
  log omits addresses.
- [UartSkywalk.c](../UniXNU-fydetabduo/package/FydetabBluetooth/UartSkywalk.c)
  binds the control endpoint to the 21H461 daemon and the pipe to its PID.
  H4 uses 8 KiB FIFOs in each direction. A new session starts only after
  both rings and the channel are ready. The pump retains unsent bytes on
  short writes and discards pending data when the session changes.
- The [bootstrap overlay](../UniXNU-fydetabduo/patches/xnu/fydetab-bt-bootstrap.patch)
  exposes the board's `bluetooth/BlueTool` at `/usr/sbin/BlueTool` through a
  read-only union in mode 2. The original `bluetoothd` handles pairing and
  key storage. The [XPC adapter](../UniXNU-fydetabduo/hal/FydetabBluetoothBootstrap.c)
  answers `boot`, `init` and `deepsleep` using read-only driver status and
  firmware queries. Arbitrary controller commands are unsupported.

## Host checks

Run from the repository root. The XPC reply test requires Darwin.

```sh
(
  set -e
  exe=$(mktemp)
  trap 'rm -f "$exe"' EXIT
  for src in UniXNU-fydetabduo/package/FydetabBluetooth/tests/test-*.cpp
  do
    c++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined \
      -fno-sanitize-recover=all "$src" -o "$exe"
    "$exe"
  done
  python3 -B -m unittest -v UniXNU-fydetabduo/tests/test-bluetooth-*.py \
    UniXNU-fydetabduo/tests/test-peripheral-modes.py
)
```

For a byte-for-byte simulated transfer of the local HCD, also compile
`test-bcm-patch.cpp` with `-DFYDETAB_TEST_LOCAL_HCD` and `-I` pointing at the
generated `tree/build/fydetab-bluetooth` directory.
