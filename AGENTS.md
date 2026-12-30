# AGENTS.md — AI Agent & Contributor Guide for Fydetab Duo iPadOS

This file gives coding agents and LLMs exact guardrails, hardware facts, build steps, and open milestones for **Fydetab_duo_iPadOS**.

## Hard Safety Rules (Non-Negotiable)

1. **Zero-Brick eMMC Redline**: NEVER touch `/dev/mmcblk0` (internal 256 GiB eMMC containing FydeOS). Keep `&emmc { status = "disabled"; };` in `UniXNU-fydetabduo/dts/fydetabduo.dts`. Every microSD flasher MUST verify `/sys/block/mmcblk1/device/type == SD` before opening the device.
2. **Never Commit Proprietary Binaries or Large Files**: Never add Apple IPSWs, `mali_csffw.bin`, `mali_csffw.inc`, `gpu_files.inc`, Wi-Fi/touch firmware blobs, `.img`, `.itb`, `.macho`, or upstream checkouts under `refs/` to git.
3. **Darwin Mach-O Inline Assembly Rule**: The kernel target uses the Darwin Mach-O assembler, where `;` starts a comment. Always separate inline assembly instructions with `\n\t`, never `;`. `build-fydetabduo-kernel.sh` enforces this automatically.
4. **ADT Interrupt Rule**: Never add an `interrupts` property to exported DTS nodes under `UniXNU-fydetabduo/dts/fydetabduo.dts` (ADT `interrupt-parent` without `AAPL,phandle` causes an IOKit NULL dereference).
5. **1000-Byte Kernel Command Line Limit**: `unixnu build payload` rejects `kernel_args` longer than 1000 bytes. Keep `board.toml` defaults below 880 bytes so menu variants in `patch-fydetab-toml.py` fit.
6. **Always Package ESP via 4-Gate `pack-fydetabduo-esp.sh`**: NEVER invoke bare `./unixnu build payload` directly. Always run `UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh [--publish]` so `--owner-trust-cache`, `--data-ramdisk`, `--gpu-addon`, `--unique-chip-id`, `NGPUADD2` GPU + `Evb10Audio.driver` entries (Gate 1b), ADT `buttons/home-button-type=2`, and `<1000B` cmdline checks are hard-enforced.
7. **Keep Fat-LTO + 8 MiB Compiler Stacks in `NativeMaliMetal`**: Never strip `lto = "fat"` / `codegen-units = 1` in `UniXNU-fydetabduo/scripts/malimetal/build-bridge.sh` and always apply `0003-disable-tile-reach-capture-on-panvk.patch` + `0004-apple-8mb-compiler-thread-stack.patch` (iOS 512 KiB GCD threads overflow without 8 MiB compiler stack offloading, and PanVK hangs in `bi_register_allocate` if `OwnedModule::TileReach` is enabled).
8. **UEFI & FydeOS SD Flash Guardrails**: Keep `RK_EMMC_ENABLE = FALSE`, `ENABLE_MEMMAP_DIAG = FALSE`, and `PcdDebugPropertyMask = 0x02` in `UniXNUFydetabDuo.dsc`. See `docs/PITFALLS_AND_SOLUTIONS.md` for full RCA and external disk ejection order (`/Volumes/UnixnuWork` before `/Volumes/XW-Data`).

## Hardware Profile (Fyde Innovations Fydetab Duo)

- **SoC**: Rockchip RK3588S (4× Cortex-A76 + 4× Cortex-A55, Mali-G610 MP4, 8 GiB LPDDR4X).
- **RAM Map (UEFI v4 verified)**:
  - Lower bank: 2657 MiB free at `0x40000000..0xE6189000` (32-bit DMA bounce pool for OHCI at `0x62000000`, mapped via `ml_io_map_wcomb`).
  - Upper bank: 4096 MiB contiguous free at `0x100000000..0x200000000` (XNU owns `0xF8000000` = 3.875 GiB).
- **Display & In-Cell Touchscreen**: 12.35" CSOT `PNC357DB1-4` 1600×2560 portrait MIPI DSI0 4-lane D-PHY with 1/3 VESA DSC (`H: 1600 1660 1680 1700`, `V: 2560 2672 2676 2694`, exact integer `V0PLL = 1100 MHz / 4 = 275.000 MHz` via `Vop2Dxe.c` override to avoid upstream `CruLib` signed-`k` `-0.5` bug, `DsiLaneRate = 676000`, `LP2HS = 0x8dd26`), linear BGRX8888 GOP (`PcdDisplayRotationDefault = 0`), backlight `PWM14_M1` @ 40 kHz (`0xFEBF0020`, `GPIO4_B2` func `0xB`). Himax `HX83121A` dual-chip TDDI on `I2C4` @ `0x48` (400 kHz Fast Mode with 100 kHz fallback, prio 92, `TP_RST = GPIO1_PB4` released post-`VIDEO_MODE`, `TP_INT = GPIO1_PB5` active-low) -> `FydetabPower` + `NativeHidInput` 10-finger `IOHIDDevice` with edge-tip gesture injection (see `docs/TOUCHSCREEN_BRINGUP.md`). Portrait on-screen keyboard uses 4 `UIKitCore` `text_fixups` in `board.toml` to route to classic `UIKBKeyplaneView` without right-edge clipping.
- **Storage**: Removable microSD slot `mmc@fe2c0000` (Synopsys DW-MSHC v2.70a, 4-bit polled PIO in `Rk3588Sdmmc`, verified 4.33 GiB / 0 errors).
- **Folio Keyboard & Touchpad**: Magnetic pogo port powered by `POGO_EN_SOC` (`GPIO0_D0` @ `0xFD8A0000`) -> `USB20_HOST1` OHCI (`0xFC8C0000`, after halting/clearing EHCI `0xFC880000` `CONFIGFLAG=0`) -> `GL852G` (`05e3:0610`) Hub -> Low-Speed `1c4f:007c` (If0 Boot Keyboard, If1 Touchpad Report ID 3). Must use staggered 8 ms periodic schedule (1 ms triggers Hub EOF2 babble `st=0x301`).
- **Power, Clocks & Remaining Peripherals (captured in `docs/hw-live-dump/fydetab-hw-dump.txt` and `docs/hw-index/devices.md`)**:
  - Battery Fuel Gauge, Charger & Shutdown: `sbs-battery` on `I2C5` @ `0x0b` + `SC8886` status on `I2C6` @ `0x6b` + lock-free pre-mapped `PWM14`/`SPI2` RK806 `DEV_OFF` (`0x72 |= BIT(0)`) & 6s prio-95 halt watchdog (working, 0-panic verified `boot-18..23`)
  - RTC & Timezone: `hym8563` on `I2C6` @ `0x51` + default `Asia/Shanghai` localtime patch (`fydetab-default-timezone.patch`) (working)
  - CPU/GPU DVFS: `rk3588-dvfs=6` (`rk3588-dvfs-boost-ms=600`, `rk3588-gpu-min=400`) governing A55 (`RK806 DCDC2`), dual A76 (`RK8602`/`RK8603` @ `I2C0 0x42/0x43`), and Mali-G610 (`RK806 DCDC1`) (working)
  - Audio Codec & HAL: Everest `ES8323` on `I2C7` @ `0x11` + `I2S0` (`0xfe470000`, 12.288 MHz MCLK) in `FydetabAudio` (`hp-con=GPIO4_A4`, `spk-con=GPIO4_A5`, `hp-det=GPIO1_C0` — **NEVER** EVB10's `GPIO4_A2`, which is Fydetab's main `vcc_5v0` rail) + `hal/Evb10AudioPlugIn.c` bundled into `NativeMaliMetal.addon` (working, verified `boot-22..23`)
  - Hardware Volume Keys: RK3588 SARADC v2 ch1 (`0xfec10000`, 1.8 V ref, Vol+ `<260 mV`, Vol- `260..1150 mV`, 20 ms poll / 40 ms debounce) in `FydetabPower` `keysThread` -> `native_buttons_set_sink` -> `NativeHidInput` Report 2 Consumer `0xE9`/`0xEA` (working, verified `boot-23`)
  - Wi-Fi/BT: `AP6275P` (`BCM43752A2`, PCIe `pcie2x1l2` segment 4; 104 ms FW boot, bidirectional TCP/IP, 5536B `ioctl 386` LQM full bars verified `boot-47/72`); BT on `UART9` M2 (`BCM4362A2` 508-record PatchRAM in 1.39 s, `FCR=0x87` 32B FIFO trigger, `H4Pump::drain()`, `fydetab-bt-vmm-hide.patch`, phone pairing/SSP/encryption verified `boot-73`)
  - Screen Recording & VENC: `RKVENC0` (`0xfdbd0000`, 48 MiB EFI DMA window `0x6a000000`) + `AppleAVE2Driver` (`mediaplaybackd`/`avconferenced` allowlisted) + 4 `QuartzCore` `rgb_to_420f` GPU-clone `text_fixups` + `NativeLegacyDisplay` slots 206/207 (43 frames of `1200×1920` H.264 on `boot-73`, first three ≈4.45 ms each, file persistence unverified)
  - Sensors & Backlight: `LIS2DW12` (`I2C3 0x19` + 2 CoreMotion accel-only `text_fixups`), Hall lid sensor (`GPIO0_D3`), non-latching `PWM14` backlight (`1..1024`) + charging LED on/off indicator (`boot-47/62`)
  - Built-in Mic: `PDM1` (`0xfe4c0000`, `GPIO1_B2`/`B3`, 16× gain + 200 ms/20 ms ramp, `ReadInput`-gated) verified on Entry 1 (`boot-56`/`64`); Entry 2 Safari routing regression open (`boot-73`)
- **Peripheral index**: Before writing a driver, read `docs/hw-index/README.md`. Bus addresses and GPIOs in `docs/hw-index/devices.md` override guesses from the SoC default pinctrl. UART2 on this board is M0, not the `rk3588s.dtsi` M1 default. The Linux-for-Fydetab `g18p0/mali_csffw.bin` is not the firmware pinned by `Ken-u/Mali`.

## Quick Build & Verification Workflow for Agents

1. Verify upstream repos exist in `refs/` (see `README.md` for exact commits), `Ken-u/Mali` (`7167b67ccb20`) is cloned into `UniXNU-fydetabduo/package/Mali`, `mali_csffw.bin` (SHA-256 `8e7c821a...`) is placed in `.cache/firmware/`, and `UNIXNU_IPSW` points to `iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw`.
2. Run host unit tests before touching storage or launchd-plist patches:
   ```bash
   c++ -std=c++17 -Wall -Wextra -Werror UniXNU-fydetabduo/package/Rk3588Sdmmc/tests/test-sdmmc-host.cpp -o /tmp/test-sdmmc && /tmp/test-sdmmc
   python3 -m unittest -v UniXNU-fydetabduo/tests/test-launchd-disabled.py
   ```
3. Build UEFI (`uefi-fydetabduo/build.sh`) and the two-pass XNU kernel (`UniXNU-fydetabduo/scripts/build-fydetabduo-kernel.sh` inside Ubuntu 24.04 with `/opt/unixnu-linux` on `PATH` and `UNIXNU_LLVM_OBJCOPY=/usr/bin/llvm-objcopy`).
4. Note: `UniXNU-fydetabduo/scripts/apply-fydetab-armcpu-patches.py` patches `refs/UniXNU/drivers/ArmCpu/ArmCpu.cpp` during the kernel build (because upstream `ArmCpu` widened `ARMCPU_SMP_SLOTS` 8→16 and merged `sep-asm`). Boot-arg for SMP is `smp=1` (NOT `sheng-smp=1`).
5. When changing `hal/Evb10AudioPlugIn.c`, rebuild/merge `Evb10Audio.driver` into `NativeMaliMetal.addon` and update the 3-binary owner TrustCache via `python3 UniXNU-fydetabduo/scripts/build-fydetabduo-audio-hal.py` (stages macOS CoreAudio headers on the host to avoid APFS `decmpfs` NUL reads over VirtioFS). Always package the 256 MiB ESP with `UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh --publish`, then stream-flash via `fydeos-lan-flash-sd.sh <HOST_URL> esp` (~10 s once `userdata` is written).

## Next Engineering Milestones

1. **Stage 3A & 3B Verified on Real Hardware (`boot-7`)**: UEFI -> UniXNU -> iPadOS 17.7.11 Home Screen, 60 Hz VOP2 direct scanout, `NativeMaliMetal.addon` (PanVK + 8 MiB stack-isolated `metal2vulkan` fat-LTO bridge), Settings -> About -> iPadOS Version, folio keyboard/touchpad/Home key, SBS battery (`I2C5 0x0b`), HYM8563 RTC (`I2C6 0x51`), and 512 MiB `FYDELOG2` persistent SD ring logger are all working on hardware.
2. **Stage 3C Verified on Real Hardware (`boot-15` through `boot-23`)**:
   - **Touchscreen (`boot-15`)**: Fixed upstream `edk2-rk3588` `CruLib` signed-`k` (`0x8000 = -0.5` -> `273 MHz`) drift via pure-integer `V0PLL = 1100.000 MHz / 4 = 275.000 MHz` (`Vop2Dxe.c`) + `LP2HS=0x8dd26` + post-`VIDEO_MODE` `TP_RST`; upgraded to 400 kHz Fast Mode (100 kHz fallback) + priority 92 (`boot-18..23`). See `docs/TOUCHSCREEN_BRINGUP.md`.
   - **0-Panic Slide-to-Power-Off (`boot-18`)**: Fixed upstream XNU `set_rootvnode()` missing `fd_cdir` `vnode_ref` (`fydetab-rootvnode-cdir-ref.patch`), pre-mapped lock-free `PWM14`/`SPI2` RK806 `DEV_OFF` (`fydetab-halt-system-off.patch`), and added 6s prio-95 halt watchdog (`fydetab-halt-watchdog.patch`).
   - **Portrait Keyboard, Timezone & Settings Freeze (`boot-19..21`)**: Added 4 UIKitCore `text_fixups` (classic `UIKBKeyplaneView`, no right-edge clipping), default `Asia/Shanghai` timezone (`fydetab-default-timezone.patch`), and `com.apple.fairplayd.A2` launchd disable (`fydetab-disable-fairplayd.patch` + ASan/UBSan test) fixing Settings → About → Name `Done` deadlock.
   - **ES8323/I2S0 Audio & CoreAudio HAL (`boot-22`)**: Stereo speakers (`GPIO4_A5`) and 3.5 mm headphones (`GPIO4_A4`) with 200 ms debounced `GPIO1_C0` hot-plug switching, `Evb10Audio.driver` merged into `NativeMaliMetal.addon` + Gate 1b/4 checks, 0 underruns.
   - **Hardware Volume Keys (`boot-23`)**: RK3588 SARADC v2 ch1 (`0xfec10000`) `keysThread` -> `native_buttons_set_sink` -> `NativeHidInput` Report 2 Consumer `0xE9`/`0xEA`, driving live CoreAudio volume (`105..258/1000`).
3. **Stage 3D Verified on Real Hardware (`boot-43` through `boot-73`)**:
   - **Wi-Fi, Rotation, Lid & Backlight (`boot-43..72`)**: `AP6275P` PCIe Wi-Fi 104 ms boot & `ioctl 386` LQM full signal bars (`WifiLqm.h`), `LIS2DW12` native 10 Hz accel-only rotation + landscape keyboard alignment, Hall lid blank/wake, PWM14 non-latching backlight (`boot-62`).
   - **Bluetooth Pairing (`boot-73`)**: `UART9` `FCR=0x87` (32B RX trigger fixing 300× Auto-RTS throttle) + `H4Pump::drain()` + `fydetab-bt-vmm-hide.patch` + `BlueTool` bootstrap overlay -> 1.39 s PatchRAM, 508 KB RX (`rx_dropped=0`, `lostSync=0`), phone pairing/auth/SSP/encryption verified (`links=1 auth=1 ssp=1 encrypted=1`).
   - **Hardware Screen Recording (`boot-73`)**: 4 `QuartzCore` `rgb_to_420f` GPU-clone `text_fixups` + `NativeLegacyDisplay` slots 206/207 + `AppleAVE2Driver` `mediaplaybackd` allowlist -> 43 frames of `1200×1920` H.264, first three ≈4.45 ms each. File persistence and Photos import still need verification.
   - **Built-in PDM1 Mic (`boot-56`, `boot-64`)**: 16× gain + 200 ms/20 ms startup ramp + `ReadInput` demand gating verified on Entry 1 (`5.89M` frames, `+14.6 dB` speech).
4. **Open Items (Next)**:
   - **Safari mic Entry-2 routing regression**: Compare Entry 2 with Entry 9 (`FYDETAB_DIAG=mic`, VENC only, BT only, Both off). Entry 1 differs in tracing and EFI memory settings. See `docs/PDM_MICROPHONE.md`.
   - **Screen recording Photos visibility**: Trace `replayd` → `assetsd`/`photolibraryd` with filtered `photo` events. Confirm playback in Photos.
   - **Bluetooth discovery latency & BT audio**: Measure controller acceptance, cancellation and completion before tuning Classic inquiry scheduling. Evaluate `BTAudioHALPlugin` for BT audio routing.
   - **Fingerprint (`SPI3`) & eMMC migration**: Only after a full raw backup of `/dev/mmcblk0` to external storage.
