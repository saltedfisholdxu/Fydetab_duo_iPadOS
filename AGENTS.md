# AGENTS.md — AI Agent & Contributor Guide for Fydetab Duo iPadOS

This file gives coding agents and LLMs exact guardrails, hardware facts, build steps, and open milestones for **Fydetab_duo_iPadOS**.

## Hard Safety Rules (Non-Negotiable)

1. **Zero-Brick eMMC Redline**: NEVER touch `/dev/mmcblk0` (internal 256 GiB eMMC containing FydeOS). Keep `&emmc { status = "disabled"; };` in `UniXNU-fydetabduo/dts/fydetabduo.dts`. Every microSD flasher MUST verify `/sys/block/mmcblk1/device/type == SD` before opening the device.
2. **Never Commit Proprietary Binaries or Large Files**: Never add Apple IPSWs, `mali_csffw.bin`, `mali_csffw.inc`, `gpu_files.inc`, Wi-Fi/touch firmware blobs, `.img`, `.itb`, `.macho`, or upstream checkouts under `refs/` to git.
3. **Darwin Mach-O Inline Assembly Rule**: The kernel target uses the Darwin Mach-O assembler, where `;` starts a comment. Always separate inline assembly instructions with `\n\t`, never `;`. `build-fydetabduo-kernel.sh` enforces this automatically.
4. **ADT Interrupt Rule**: Never add an `interrupts` property to exported DTS nodes under `UniXNU-fydetabduo/dts/fydetabduo.dts` (ADT `interrupt-parent` without `AAPL,phandle` causes an IOKit NULL dereference).
5. **1000-Byte Kernel Command Line Limit**: `unixnu build payload` rejects `kernel_args` longer than 1000 bytes. Keep `board.toml` defaults comfortably below 1000 bytes so menu variants in `patch-fydetab-toml.py` fit.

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

1. **Verify Phase 3A on real hardware**: boot `xnu-gui-log`, confirm `fydetab: vop-direct:` auto-detects the active `Esmart` + `VP` with `paging on`, `fydetab: hid:` registers keyboard + mouse pointer, and `mali:` initializes `mali_csffw.bin` cleanly.
2. **Build Stage 3B (`NativeMaliMetal.addon`)**: cross-compile Mesa PanVK (`libvulkan_panfrost.dylib`) + Rust `metal2vulkan` bridge + `NativeMaliMetal.bundle` via `refs/MaliMetal` (using Ubuntu 24.04 `clang-20` / `llvm-20-dev` / `libclc-20-dev` / `spirv-tools` + `iPhoneOS16.5.sdk`), package into `NGPUADD2`, pass `--gpu-addon`, and enable `mali-metal=1 evb10-gpu-addon=1`.
3. **Stage 3C Peripherals**: Himax I2C4 touchscreen driver feeding `native_touch_*` seqlock in `NativeHidInput`, ES8323 audio, AP6275P PCIe Wi-Fi, DVFS (`RK8602`/`RK8603` at `I2C0 0x42/0x43`), and optional eMMC migration only after full raw backup.
