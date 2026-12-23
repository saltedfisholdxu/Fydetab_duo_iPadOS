# AGENTS.md — AI Agent & Contributor Guide for Fydetab Duo iPadOS

This file gives coding agents and LLMs exact guardrails, hardware facts, build steps, and open milestones for **Fydetab_duo_iPadOS**.

## Hard Safety Rules (Non-Negotiable)

1. **Zero-Brick eMMC Redline**: NEVER touch `/dev/mmcblk0` (internal 256 GiB eMMC containing FydeOS). Keep `&emmc { status = "disabled"; };` in `UniXNU-fydetabduo/dts/fydetabduo.dts`. Every microSD flasher MUST verify `/sys/block/mmcblk1/device/type == SD` before opening the device.
2. **Never Commit Proprietary Binaries or Large Files**: Never add Apple IPSWs, `mali_csffw.bin`, `mali_csffw.inc`, `gpu_files.inc`, Wi-Fi/touch firmware blobs, `.img`, `.itb`, `.macho`, or upstream checkouts under `refs/` to git.
3. **Darwin Mach-O Inline Assembly Rule**: The kernel target uses the Darwin Mach-O assembler, where `;` starts a comment. Always separate inline assembly instructions with `\n\t`, never `;`. `build-fydetabduo-kernel.sh` enforces this automatically.
4. **ADT Interrupt Rule**: Never add an `interrupts` property to exported DTS nodes under `UniXNU-fydetabduo/dts/fydetabduo.dts` (ADT `interrupt-parent` without `AAPL,phandle` causes an IOKit NULL dereference).
5. **1000-Byte Kernel Command Line Limit**: `unixnu build payload` rejects `kernel_args` longer than 1000 bytes. Keep `board.toml` defaults below 880 bytes so menu variants in `patch-fydetab-toml.py` fit.
6. **Always Package ESP via 4-Gate `pack-fydetabduo-esp.sh`**: NEVER invoke bare `./unixnu build payload` directly. Always run `UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh [--publish]` so `--owner-trust-cache`, `--data-ramdisk`, `--gpu-addon`, `--unique-chip-id`, ADT `buttons/home-button-type=2`, and `<1000B` cmdline checks are hard-enforced.
7. **Keep Fat-LTO + 8 MiB Compiler Stacks in `NativeMaliMetal`**: Never strip `lto = "fat"` / `codegen-units = 1` in `UniXNU-fydetabduo/scripts/malimetal/build-bridge.sh` and always apply `0003-disable-tile-reach-capture-on-panvk.patch` + `0004-apple-8mb-compiler-thread-stack.patch` (iOS 512 KiB GCD threads overflow without 8 MiB compiler stack offloading, and PanVK hangs in `bi_register_allocate` if `OwnedModule::TileReach` is enabled).
8. **UEFI & FydeOS SD Flash Guardrails**: Keep `RK_EMMC_ENABLE = FALSE`, `ENABLE_MEMMAP_DIAG = FALSE`, and `PcdDebugPropertyMask = 0x02` in `UniXNUFydetabDuo.dsc`. See `docs/PITFALLS_AND_SOLUTIONS.md` for full RCA and external disk ejection order (`/Volumes/UnixnuWork` before `/Volumes/XW-Data`).

## Hardware Profile (Fyde Innovations Fydetab Duo)

- **SoC**: Rockchip RK3588S (4× Cortex-A76 + 4× Cortex-A55, Mali-G610 MP4, 8 GiB LPDDR4X).
- **RAM Map (UEFI v4 verified)**:
  - Lower bank: 2657 MiB free at `0x40000000..0xE6189000` (32-bit DMA bounce pool for OHCI at `0x62000000`, mapped via `ml_io_map_wcomb`).
  - Upper bank: 4096 MiB contiguous free at `0x100000000..0x200000000` (XNU owns `0xF8000000` = 3.875 GiB).
- **Display**: 12.35" CSOT `PNC357DB1-4` 1600×2560 portrait MIPI DSI0 4-lane D-PHY with 1/3 VESA DSC (`H: 1600 1660 1680 1700`, `V: 2560 2672 2676 2694`, `OscFreq = 275000 kHz`, `DsiLaneRate = 676000`), linear BGRX8888 GOP (`PcdDisplayRotationDefault = 0`), backlight `PWM14_M1` @ 40 kHz (`0xFEBF0020`, `GPIO4_B2` func `0xB`).
- **Storage**: Removable microSD slot `mmc@fe2c0000` (Synopsys DW-MSHC v2.70a, 4-bit polled PIO in `Rk3588Sdmmc`, verified 4.33 GiB / 0 errors).
- **Folio Keyboard & Touchpad**: Magnetic pogo port powered by `POGO_EN_SOC` (`GPIO0_D0` @ `0xFD8A0000`) -> `USB20_HOST1` OHCI (`0xFC8C0000`, after halting/clearing EHCI `0xFC880000` `CONFIGFLAG=0`) -> `GL852G` (`05e3:0610`) Hub -> Low-Speed `1c4f:007c` (If0 Boot Keyboard, If1 Touchpad Report ID 3). Must use staggered 8 ms periodic schedule (1 ms triggers Hub EOF2 babble `st=0x301`).
- **Unported Peripherals (captured in `docs/hw-live-dump/fydetab-hw-dump.txt`)**:
  - Touchscreen: Himax `hxcommon` on `I2C4` @ `0x48`
  - Audio Codec: Everest `ES8323` on `I2C7` @ `0x11` (compatible with `ES8388`)
  - Battery Fuel Gauge: `sbs-battery` on `I2C5` @ `0x0b`
  - RTC: `hym8563` on `I2C6` @ `0x51`
  - Wi-Fi/BT: `AP6275P` (`BCM43752A2`, PCIe)

## Quick Build & Verification Workflow for Agents

1. Verify upstream repos exist in `refs/` (see `README.md` for exact commits), `Ken-u/Mali` (`7167b67ccb20`) is cloned into `UniXNU-fydetabduo/package/Mali`, `mali_csffw.bin` (SHA-256 `8e7c821a...`) is placed in `.cache/firmware/`, and `UNIXNU_IPSW` points to `iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw`.
2. Run host unit tests before touching storage code:
   ```bash
   c++ -std=c++17 -Wall -Wextra -Werror UniXNU-fydetabduo/package/Rk3588Sdmmc/tests/test-sdmmc-host.cpp -o /tmp/test-sdmmc && /tmp/test-sdmmc
   ```
3. Build UEFI (`uefi-fydetabduo/build.sh`) and the two-pass XNU kernel (`UniXNU-fydetabduo/scripts/build-fydetabduo-kernel.sh` inside Ubuntu 24.04 with `/opt/unixnu-linux` on `PATH` and `UNIXNU_LLVM_OBJCOPY=/usr/bin/llvm-objcopy`).
4. Note: `UniXNU-fydetabduo/scripts/apply-fydetab-armcpu-patches.py` patches `refs/UniXNU/drivers/ArmCpu/ArmCpu.cpp` during the kernel build (because upstream `ArmCpu` widened `ARMCPU_SMP_SLOTS` 8→16 and merged `sep-asm`). Boot-arg for SMP is `smp=1` (NOT `sheng-smp=1`).
5. Package the 256 MiB ESP with `unixnu build payload` + `patch-fydetab-toml.py`, then stream-flash via `fydeos-lan-flash-sd.sh <HOST_URL> esp` (~10 s once `userdata` is written).

## Next Engineering Milestones

1. **Stage 3A & 3B Verified on Real Hardware (`boot-7`)**: UEFI -> UniXNU -> iPadOS 17.7.11 Home Screen, 60 Hz VOP2 direct scanout, `NativeMaliMetal.addon` (PanVK + 8 MiB stack-isolated `metal2vulkan` fat-LTO bridge), Settings -> About -> iPadOS Version, folio keyboard/touchpad/Home key, SBS battery (`I2C5 0x0b`), HYM8563 RTC (`I2C6 0x51`), and 512 MiB `FYDELOG2` persistent SD ring logger are all working on hardware.
2. **Stage 3C P0 — Himax `HX83121A` Dual-Chip Cascade Touchscreen (`I2C4 0x48`)**: Extract read-only timing/register init from FydeOS `panel-simple-dsi-fyde` + `himax_tp.ko` to resolve Master-Slave cascade handshake stall at TCON slot `0x0a` (`0x0dc6e` -> 1.0s WDT `excp 0xec`, `0x20017eb0=1` vs `4`); see `docs/PITFALLS_AND_SOLUTIONS.md` Section 2.
3. **Stage 3C P1 — Polish & Remaining Peripherals**: Drop `mali-plugin-stacks=Preferences` debug overhead + add Cortex-A76 DVFS (`RK8602`/`RK8603` at `I2C0 0x42/0x43`) for faster cold shader compiles, port ES8323 audio (`I2C7 0x11`) and AP6275P PCIe Wi-Fi/BT, and consider eMMC migration only after full raw backup.
