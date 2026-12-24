# Himax HX83121A In-Cell Touchscreen Bring-Up (Fydetab Duo / iPadOS 17.7.11)

This document records the complete hardware analysis, root-cause diagnosis, firmware/kernel architecture, and real-hardware verification (`boot-15`) for the **12.35" CSOT `PNC357DB1-4` In-Cell TDDI touchscreen (Himax `HX83121A` dual-chip Master-Slave cascade)** running under **UEFI (`edk2-rk3588`) + UniXNU + iPadOS 17.7.11 (21H461)** on the Fyde Innovations Fydetab Duo (`RK3588S`).

---

## 1. Hardware Topology & Signal Coupling

The Fydetab Duo uses an **In-Cell TDDI** (Touch and Display Driver Integration) panel in a dual-chip cascade topology where touch sensing is tightly synchronized to the live MIPI DSI video timing:

| Signal / Interface | RK3588S Controller / Pin | Configuration |
| --- | --- | --- |
| **Display Pipeline** | `VOP2 VP2` -> `DSC0` (1/3 VESA DSC) -> `MIPI DSI0` (`0xFDE20000`) -> `DCPHY0` (`0xFEDA0000`) | 4-lane D-PHY, `676 Mbps/lane`, `1600x2560` portrait, `275.000 MHz` pixel clock (`H: 1600/60/20/20`, `V: 2560/112/4/18`) |
| **Touch I2C Bus** | `I2C4` (`0xFEAC0000`, `i2c4m3`: `SCL=GPIO1_PA3`, `SDA=GPIO1_PA2`) | 7-bit address `0x48`, Himax AHB register protocol + `0x30` event stack |
| **Touch Reset (`TP_RST`)** | `GPIO1_PB4` (bank 1, pin 12, active-low reset) | Held LOW across MIPI DCS init (`0x11`/`0x29`), released HIGH only after `VIDEO_MODE` starts |
| **Touch Interrupt (`TP_INT`)** | `GPIO1_PB5` (bank 1, pin 13, active-low level) | Asserted LOW by HX83121A whenever a coordinate or all-leave packet is ready on stack `0x30` |
| **Panel Reset (`LCD_RST_N`)** | `GPIO3_PC6` (active-high enable) | Driven HIGH and held (matching openFyde `panel-fydetab.c`, no extra low pulse before `0x11`/`0x29`) |
| **Panel Power Rails** | `vcc_lcd_en` (`GPIO4_PA3`), `avdd` (`GPIO3_PA7`, +5.5 V), `avee` (`GPIO3_PA6`, -5.5 V) | Powered sequentially with 5 ms rail settle delays |

Because the HX83121A is an **in-cell cascade TDDI**, the Master IC and Slave IC synchronize their internal TCON time-division slots (`0x80020E08`) directly against the incoming MIPI DSI horizontal/vertical blanking timing. If the DSI pixel clock drifts or the reset sequence runs out of order, the Master IC waits in TCON slot `0x0a` for the Slave handshake word (`0x5555AAAA` / `0xAAAA6666`), trips its 1.0 s watchdog (`excp 0xec`), and remains stuck in Display-Off/LPWUG state (`0x20017EB0 = 0x1`) even though the LCD image looks visually normal.

---

## 2. End-to-End Architecture

```mermaid
flowchart LR
  subgraph UEFI["UEFI (uefi-fydetabduo)"]
    VOP["Vop2Dxe.c override<br/>V0PLL integer 1100 MHz / 4<br/>= exact 275.000 MHz (k=0)"]
    PANEL["CsotDsiPanel.c<br/>Power rails + 57-cmd DCS<br/>Hold TP_RST LOW"]
    DSI["DwMipiDsi2Lib.c override<br/>LP2HS = 0x8dd26<br/>Enter VIDEO_MODE -> TP_RST HIGH"]
    VOP --> PANEL --> DSI
  end

  subgraph XNU["XNU Kernel (UniXNU-fydetabduo)"]
    I2C["FydetabPower.cpp<br/>Polled I2C4 @ 0x48<br/>Preload TP_RST HIGH<br/>AHB init + 68B stack 0x30 poll"]
    SEQ["Lock-Free Seqlock<br/>native_touch_seq / count / ids / xs / ys"]
    HID["NativeHidInput.cpp<br/>Dedicated touchOnly IOHIDDevice<br/>Report ID 3 (10 fingers, 0..32767)<br/>dispatchEvent vtable edge-tip 0x800"]
    DVFS["Rk3588DvfsBoard.cpp<br/>native_touch_hid_reports -> CPU/GPU boost"]
    I2C --> SEQ --> HID
    HID --> DVFS
  end

  subgraph IPADOS["iPadOS 17.7.11 Userland"]
    IOHID["IOHIDEventDriver -> backboardd -> SpringBoard / UIKit"]
  end

  DSI --> I2C
  HID --> IOHID
```

---

## 3. Root-Cause Diagnosis: Solving the Cascade Stall

### 3.1 Symptom Observed in `boot-6` through `boot-13`

Early bring-up established reliable I2C4 communication (`ack=1`, SPI flash firmware `fw=0x4104c20b`, `cfg=0xa3f2bc`, `cid=0xb5aa5`, matching stock FydeOS), and the 1600x2560 display rendered cleanly at ~60 Hz. However, the touch controller consistently failed to enter active touch scan mode:

- `0x20017EB0` stayed at `0x1` (Display-Off / LPWUG) instead of `0x4` (Display-On active scan).
- `0x80020E08` (TCON slot counter) froze at `0x0a`, with `0x80021224 = 0x57` instead of `0x12`.
- Every ~1.0 second, the NDS32 V3m firmware tripped its cascade watchdog and emitted `0xEC` exception frames on register `0x30`.

### 3.2 Systematic Elimination of Hypotheses

By comparing live FydeOS 6.12.54 telemetry (`.cache/hw-logs/fydeos-diag/` and `docs/hw-live-dump/fydeos-golden-display-regs.txt`) 1:1 against XNU kernel snapshots across `boot-6`..`boot-13`, and disassembling both `Himax_firmware.bin` and FydeOS `himax_tp.ko`:

1. **DCS init table & firmware**: Confirmed byte-for-byte identical across all 57 commands (1,096 bytes) and identical flash firmware (`0x4104c20b`).
2. **Reset ordering (`boot-8` -> `boot-10`)**: Holding `TP_RST` LOW through `0x11`/`0x29` and releasing it strictly after `VIDEO_MODE` eliminated the early 1.0 s watchdog (`rst` improved from `0x10` to `0x2`), and `LCD_RST_N` matched `panel-fydetab.c`. Yet `eb0` remained `0x1`.
3. **DSI PHY LP->HS timing (`boot-11`)**: Matched FydeOS measured `DSI2_PHY_LP2HS_MAN_CFG = 0x8dd26` (replacing D-PHY formula default `0x94950`, while `HS2LP = 0x7c290` already matched). `eb0` still remained `0x1`.
4. **Linux post-display re-init (`boot-12`, `boot-13`)**: Replicating `himax_tp.ko` `hx83121a_sense_off` (TCON `0x80020020` + ADC `0x80020094` pulse) and `himax_mcu_power_on_init` cleanly entered safe mode (`0x0C`) and reloaded (`0x72C0`), yet `eb0` stayed `0x1`.

### 3.3 The Smoking Gun: `edk2-rk3588` `CruLib` Signed Fractional-`k` Bug

Inspecting `CRU` PLL registers and `refs/edk2-rk3588/edk2-rockchip/Silicon/Rockchip/Library/CruLib/CruLib.c` (`CRU_PllV1SetByAuto`) uncovered the exact single hardware difference:

- The panel requires an exact **`275.000 MHz`** pixel clock (`H_total = 1700`, `V_total = 2694`, `1700 * 2694 * 60.046 Hz = 275.000 MHz`).
- Upstream `CruLib` attempted to program `V0PLL = 825 MHz` (`/3 = 275 MHz`) with fractional parameter **`k = 0x8000`**, assuming unsigned `+0.5`.
- On RK3588 hardware, `PLL_CON2[15:0]` (`k`) is a **signed 16-bit two's-complement** value, where **`0x8000 = -0.5`**, NOT `+0.5`!
- Consequently, `V0PLL` actually locked at **`819.000 MHz`** (`819 / 3 = 273.000 MHz`, `-0.73%`, `~59.6 Hz`).
- Inside the HX83121A, the frame-timing counter `0x900000FC` measured **`0x4154`** instead of FydeOS's **`0x40B7..0x40C7`**, pushing the in-cell TCON sync out of the Master-Slave cascade lock window.

### 3.4 Clean Integer-PLL Solution (`boot-14` -> `boot-15`)

- **Proof of root cause (`boot-14`)**: Switching `DCLK_VOP2_SRC` to an exact integer `1100 MHz / 4 = 275.000 MHz` via `AUPLL` immediately flipped the HX83121A into `display-on eb0=0x4 ok`, unlocked TCON slot cycling (`dbg224=0x12`), and reported real finger coordinates — confirming the pixel-clock root cause 100%. However, repurposing `AUPLL` (normally `786.432 MHz` for audio/clock tree) and putting `V0PLL` into slow mode (`MODE_CON00=0x145`) caused UEFI display initialization to blank out.
- **Production fix (`boot-15`)**: Leave `AUPLL` (`786.432 MHz`) and `CRU_MODE_CON00` (`0x155`, all PLLs normal) completely untouched. Program **`V0PLL` itself in pure integer mode (`k = 0`)**:
  - `m = 550`, `p = 3`, `s = 2`, `k = 0` -> `F_out = (24 MHz / 3) * 550 / 2^2 = 1100.000 MHz`
  - `CLKSEL_CON112 = 0x43` (`mux = 2` = `V0PLL`, `div = 3 + 1 = 4`) -> **`DCLK_VOP2_SRC = 275.000 MHz` exact**
  - Fully preserves `Rk3588CruLib.c`'s `ASSERT(mux == 2)` invariant and all UEFI/XNU audio clocks.

---

## 4. Implementation Details

### 4.1 UEFI Overlay: Integer `V0PLL`, Panel Reset & DSI Timing

1. **[`uefi-fydetabduo/UniXNUFydetabDuo/Override/Vop2Dxe/Vop2Dxe.c`](../uefi-fydetabduo/UniXNUFydetabDuo/Override/Vop2Dxe/Vop2Dxe.c)** (`Vop2SetClk`):
   - Intercepts `Rate == 275000000ULL` before `VP2`/`DSC0`/`Esmart2` enable.
   - Places `V0PLL` into slow mode, powers it down, programs `CON0=550`, `CON1=(p=3, s=2)`, `CON2=0` (`0xFFFF0000` write-masked), powers up and waits for `PLL_LOCK` (`CRU+0x0178` bit 15).
   - Restores `CRU_MODE_CON00 = 0xFFFF0155` and writes `CRU_CLKSEL_CON112 = (0x7F << 16) | 0x43` (`V0PLL / 4 = 275.000 MHz`).
2. **[`uefi-fydetabduo/UniXNUFydetabDuo/Library/RockchipPlatformLib/CsotDsiPanel.c`](../uefi-fydetabduo/UniXNUFydetabDuo/Library/RockchipPlatformLib/CsotDsiPanel.c)** (`CsotDsiPanelPrepare`):
   - Drives `vcc_lcd_en` (`GPIO4_PA3`), `avdd` (`GPIO3_PA7`), `avee` (`GPIO3_PA6`), and `LCD_RST_N` (`GPIO3_PC6`) HIGH sequentially with exact spec delays.
   - Configures `TP_RST` (`GPIO1_PB4`) as output LOW and `TP_INT` (`GPIO1_PB5`) as input with pull-up, holding the touch MCU in reset during the 57-command DCS init sequence (`0x11` SLPOUT + 120 ms, `0x29` DISPON + 20 ms).
   - Provides exact FydeOS native mode timings (`H: 1600/60/20/20`, `V: 2560/112/4/18`, `OscFreq = 275000`, `DsiLaneRate = 676000`).
3. **[`uefi-fydetabduo/UniXNUFydetabDuo/Override/DwMipiDsi2Lib/DwMipiDsi2Lib.c`](../uefi-fydetabduo/UniXNUFydetabDuo/Override/DwMipiDsi2Lib/DwMipiDsi2Lib.c)**:
   - Sets `DSI2_PHY_LP2HS_MAN_CFG = 0x8dd26` on DSI0 to match live FydeOS D-PHY timing.
   - Releases `TP_RST` (`GPIO1_PB4` HIGH + 50 ms settle) in `dw_mipi_dsi2_connector_enable()` strictly *after* `dw_mipi_dsi2_enable()` enters `VIDEO_MODE`.
4. **[`uefi-fydetabduo/build.sh`](../uefi-fydetabduo/build.sh)**:
   - Overlays both `DwMipiDsi2Lib` and `Vop2Dxe` ahead of upstream `edk2-rk3588` in `PACKAGES_PATH`.

### 4.2 XNU Kernel Driver: `I2C4` Polled Master & HX83121A Protocol

Located in **[`UniXNU-fydetabduo/package/FydetabPower/FydetabPower.cpp`](../UniXNU-fydetabduo/package/FydetabPower/FydetabPower.cpp)**:

- **Glitch-Free GPIO & Clock Setup (`touchThread`, `initHardwareClocksAndMux`)**:
  - Preloads `GPIO1_PB4` (`TP_RST`) data register (`SWPORT_DR_L` bit 12) HIGH and output direction *before* switching `BUS_IOC` IOMUX (`GPIO1_PB4/PB5 -> func 0`), preventing an accidental reset glitch after UEFI display-on.
  - Ungates `PCLK_I2C4` (CRU gate 171) and `CLK_I2C4` (CRU gate 179), routes `GPIO1_PA2/PA3` to `func 9` (`i2c4m3`), reads `CRU_CLKSEL_CON38` bit 9 (100 vs 200 MHz source clock), and initializes the polled RK3588 I2C master (`RkI2c`) at `100 kHz`.
- **Two-Phase Arbitrary-Length I2C Transfers (`RkI2c::readAfterWriteRaw`)**:
  - Writes the 1-byte Himax command, issues a repeated-START read, and drains the 32-byte hardware RX FIFO across multiple chunks (`kModeTrx` -> `kModeRx`), supporting both 4-byte AHB register reads (`0x08`) and 68-byte touch event stack reads (`0x30`).
- **Non-Destructive Bring-Up & Telemetry**:
  - Waits for `NativeHidInput` to register its touch sink (`native_touch_set_sink`), verifies I2C ACK on command `0x13`, enables AHB burst mode (`0x13=0x31`, `0x0D=0x12`), clears LPWUG suspend (`0x10007FD0 = 0`), and polls `0x20017EB0` until `0x04` (Display-On).
  - Retains the Linux `hx83121aSenseOff` + `hx83121aPowerOnInit` sequence purely as a fallback if `eb0 != 4` (not triggered on `boot-15`, where `eb0=0x4` succeeds immediately on attach).
- **Packet Decoding & Lock-Free Publication**:
  - Polls `TP_INT` (`GPIO1_PB5` low); on assertion, reads 68 bytes from command `0x30`.
  - Rejects exception patterns (`0xEB..0xEE`), verifies the 8-bit additive checksum (`sum & 0xFF == 0`, 68-byte or 56-byte frame), and drains the remaining 60 bytes if `buf[52]` indicates a non-coordinate diagnostic frame.
  - Decodes up to 10 contacts (`x = BE16(buf[4i..4i+1])`, `y = BE16(buf[4i+2..4i+3])`, validated against `1600x2560`), handles explicit `0xFF` all-leave packets (plus a 1.5 s safety timeout if an all-leave IRQ is ever missed), and publishes the active contact set into `native_touch_*` under a seqlock with `dmb ish` barriers before invoking `gTouchSink`.

### 4.3 XNU HID Digitizer & iPadOS Edge-Gesture Support

Located in **[`UniXNU-fydetabduo/package/FydetabHid/NativeHidInput.cpp`](../UniXNU-fydetabduo/package/FydetabHid/NativeHidInput.cpp)**:

- **Separate `touchOnly` `IOHIDDevice`**: Registered independently from the folio keyboard and touchpad mouse services so `backboardd` matches Primary Usage `Digitizer / Touch Screen` (`0x0D / 0x04`) with `Built-In = true`.
- **Report ID 3 (10-Finger Multitouch Descriptor)**:
  - Each finger slot carries `Tip Switch`, `Touch Valid` (always `1` so `IOHIDEventDriver` never classifies a finger as a palm), 8-bit `Contact Identifier`, and 16-bit X/Y normalized from `0..1599 x 0..2559` to `0..32767`.
  - Tracks previously active contact IDs (`prevIds[]`) by identifier rather than slot index, emitting explicit tip-up records (`flags = 0x02`) at the last known coordinates whenever a finger lifts while other fingers remain down.
- **iPadOS Screen-Edge Gesture Injection (`namespace edge`)**:
  - Stock `IOHIDEventDriver` does not set `kIOHIDDigitizerEventFromEdgeTip` (`0x800`), without which SpringBoard's `SBHomeGesturePanGestureRecognizer` and `SBFluidSwitcherScreenEdgePanGestureRecognizer` reject edge swipes.
  - `edge::install()` clones the `IOHIDEventDriver` vtable for this device only and wraps `dispatchEvent` (slot 198) to tag contacts starting within a **64-pixel (~6.5 mm / 32 pt)** border strip with `kIOHIDDigitizerEventFromEdgeTip` for the full lifetime of that contact.
- **Touch-Boost DVFS Integration**:
  - **[`UniXNU-fydetabduo/package/Rk3588DvfsBoard.cpp`](../UniXNU-fydetabduo/package/Rk3588DvfsBoard.cpp)** feeds `native_touch_hid_reports` into `rk3588_dvfs_activity()` so touch interaction boosts CPU/GPU clocks under `rk3588-dvfs=6`.

---

## 5. Real-Hardware Verification (`boot-15`)

### 5.1 Before vs. After Register Comparison

| Signal / Register | `boot-13` (Broken `273 MHz`) | `boot-15` (Fixed `275.000 MHz`) | FydeOS Golden Reference |
| --- | --- | --- | --- |
| `V0PLL` (`CRU+0x160..178`) | `819 MHz` (`k=0x8000` signed `-0.5`) | `1100.000 MHz` (`0x226/0x83/0xffff0000/0xb800`, `k=0`) | `AUPLL 1100 MHz` (`k=0`) |
| `CRU_MODE_CON00` / `CLKSEL_CON112` | `0x155` / `0x42` (`/3 = 273 MHz`) | `0x155` / `0x43` (`/4 = 275.000 MHz`) | `0x145` / `0x63` (`/4 = 275.000 MHz`) |
| `AUPLL` | `786.432 MHz` | `786.432 MHz` (untouched) | `1100.000 MHz` |
| `0x900000FC` (HX83121A frame timer) | `0x4154` (off-spec) | `0x40b7` (in-spec) | `0x40b7..0x40c7` |
| `0x20017EB0` (Display-On state) | `0x1` (STUCK) | **`0x4` (Display-On OK)** | `0x4` |
| `0x80021224` (`dbg224`) | `0x57` (stalled) | **`0x12` (running)** | `0x12` |
| `0x80020E08` (TCON slots) | Stuck at `0x0a` | **Cycling (`0b -> 01 -> 0b -> 00`)** | Cycling |
| `0x10007B74 / 78` (scan config) | `0x02000210 / 0x702` | **`0x07060610 / 0x70d`** | `0x07060610 / 0x70d` |
| `0x10007BB0` / `0x20017F54` | Non-zero / `1` | **`0` / `0`** | `0` / `0` |
| UEFI + iPadOS Display | Works | **Works (clean EFI logo + 60 Hz desktop)** | Works |
| Touchscreen Input | Dead (`excp 0xec` WDT) | **Working (0 exceptions, 309 HID digitizer events)** | Working |

### 5.2 `boot-15` Kernel Log Excerpts

```text
mali: aupll 786431 kHz (locked 1; con 0x106 0x82 0xffff24dd, status 0x9c00)
mali: v0pll 1100000 kHz (locked 1; con 0x226 0x83 0xffff0000, status 0xb800)
fydetab-touch: attach ack=1 dr=0x1000 ddr=0x1000 ext=0xc30bd18c st=0x5 rel=0x72c0 dbg=0x97468819 dd=0x8023904 rst=0x2 ec=0x45f f0=0x1000c f4=0 f8=0x3 fc=0x40b7
fydetab-touch: display-on eb0=0x4 ok
fydetab-touch: ready st=0x5 rel=0x72c0 fw=0x4104c20b cfg=0xa3f2bc cid=0xb5aa5 dbg=0x97468819 dd=0x8023904 rst=0x2 info=0x283c0504/0x96f5020a/0x4006000a irq=0
fydetab-touch: init ahb a0=0 c4=0x7 tcon5f0=0x404->0x40a dbg224=0x12 c6010=0 i70=0xff i78=0x86
fydetab-touch: init fwram d78=0x10100 d80=0 d88=0 da8=0x10000 db4=0 dc4=0 ddc=0x1000101 eb0=0x4 f48=0 f54=0 f58=0 bb0=0 b74=0x7060610/0x70d
fydetab-touch: init slots 0b/12/0/0 | 01/12/0/0 | 0b/12/0/0 | 01/12/0/0
fydetab-touch: init soc v0pll=0x226/0x83/0xffff0000/0xb800 mode00=0x155 sel112=0x43 ...
fydetab-touch: down #1 n=1 (708,2241) pkt=68
fydetab: hid: touch report #1 down=1 slots=1 res=0x0
...
fydetab-touch: lift #1 (708,2241)->(802,2342)
opi5: hid: mouse: 21 reports to handleReport, last result 0x0, dispatched events by type: 11=309 17=18
```

---

## 6. Known Follow-Up Items

1. **Early-boot touch latency**: Immediately after boot, while `backboardd`, `SpringBoard`, and `WidgetRenderer_Default` saturate the Cortex-A76 clusters during cold startup, touch input exhibits noticeable latency before settling. Follow-up candidates include raising `I2C4` from `100 kHz` to `400 kHz` Fast Mode (cutting 68-byte stack read time from ~6.5 ms to ~1.6 ms), tuning `touchThread` scheduling priority, and optimizing early-boot DVFS / `cpul` floor behavior.
2. **Slide-to-power-off (`RB_HALT`)**: `boot-15` confirmed `fydetab: halt watchdog armed (8s)` and `vfs_unmountall(nonsystem) end`, but backlight/power remained on past 30 s — next investigation target.
3. **AP6275P Wi-Fi (`BCM43752A2`)**: PCIe Gen1 x1 link (`LTSSM 0x30011 L0`, `14e4:449d`, `chipid 0x1042aae8`) is up; firmware download and network interface registration come next.
