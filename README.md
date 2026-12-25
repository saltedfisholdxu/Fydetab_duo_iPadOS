# Fydetab Duo iPadOS (UniXNU / RK3588S)

**English** | [简体中文](README.zh-CN.md)

Porting **iPadOS 17.7.11 (21H461, `arm64`, XNU 10063.141.1)** onto the **Fyde Innovations Fydetab Duo** (`RK3588S`, 8 GiB LPDDR4X, 12.35" 1600×2560 CSOT MIPI DSI 1/3 DSC panel, magnetic folio keyboard/touchpad) using [UniXNU](https://github.com/UniXNU/UniXNU) and [edk2-rk3588](https://github.com/edk2-porting/edk2-rk3588) — running **100% from a removable microSD card** with the internal 256 GiB eMMC strictly disabled and untouched.

> **🤖 One-Line Prompt for AI Agents / LLMs**
>
> Copy and paste this single sentence to any coding agent (Claude Code, Codex, Antigravity, Cursor, etc.) to set up, build, and safely install this port on your Fydetab Duo:
>
> ```text
> Clone https://github.com/saltedfisholdxu/Fydetab_duo_iPadOS.git, read README.md and AGENTS.md first, fetch all required upstream repositories (including Ken-u/Mali and Ken-u/MaliMetal) and large external inputs listed under "Large Files & External Downloads", build the UEFI firmware, UniXNU kernel, Stage 3B NativeMaliMetal.addon, and payload/userdata images without touching internal eMMC (/dev/mmcblk0), and guide me step-by-step to flash and boot the removable microSD card (/dev/mmcblk1, type=SD only).
> ```

---

## Current Status (Real Hardware Verified — `boot-23`)

| Subsystem | Driver / Component | Status | Real-Hardware Observation |
| --- | --- | --- | --- |
| **UEFI & 2.5K Display** | `uefi-fydetabduo` (`CsotDsiPanel`, `DwMipiDsi2Lib` & `Vop2Dxe` overrides) | ✅ Verified | EL1 handoff, 1600×2560 linear BGRX8888 GOP (`0xE6C20000`), exact integer `275.000 MHz` `V0PLL` (`1100 MHz / 4`), 40 kHz PWM14 backlight, 4096 MiB contiguous RAM above 4 GiB, folio keyboard works in DarwinBoot menu |
| **XNU Kernel, SMP & System Fixes** | `xnu-10063.141.1` + `ArmCpu` (`smp=1`, `cpumask=31`) + board XNU patches | ✅ Verified (`boot-18..21`) | 4× Cortex-A76 + boot Cortex-A55 active (`evb10: smp running 4 conduit 1`), 0-panic slide-to-power-off (`RB_HALT` -> lock-free RK806 SPI2 `DEV_OFF`), default `Asia/Shanghai` timezone, `com.apple.fairplayd.A2` disabled (fixes Settings → Name `Done` freeze), 4 UIKitCore portrait keyboard alignment `text_fixups` |
| **microSD Root Storage & Logger** | `UniXNU-fydetabduo/package/Rk3588Sdmmc` (`0xFE2C0000`) | ✅ Verified | 4-bit DW-MSHC v2.70a + 512 MiB `FYDELOG2` persistent kernel ring logger; persistent 2 GiB APFS Data volume; internal eMMC (`0xFE2E0000`) disabled in DTS |
| **Folio Keyboard & Touchpad** | `UniXNU-fydetabduo/package/FydetabUsb` (`0xFC8C0000`) + `FydetabHid` | ✅ Verified | Asserts `POGO_EN_SOC` (`GPIO0_D0`), hands off EHCI→OHCI, traverses `GL852G` (`05e3:0610`) Hub, polls `1c4f:007c` keyboard + touchpad + Home key live (`errors=0`) |
| **In-Cell Touchscreen** | `FydetabPower` (`I2C4 0x48` HX83121A, 400 kHz, prio 92) + `FydetabHid` + `Vop2Dxe` | ✅ Verified (`boot-15..23`) | Exact `275.000 MHz` integer `V0PLL` + `LP2HS=0x8dd26` + post-`VIDEO_MODE` `TP_RST` unlock dual-chip TDDI cascade (`eb0=0x4 ok`, 10-finger HID + edge gestures, 400 kHz Fast Mode with 100 kHz fallback); see [docs/TOUCHSCREEN_BRINGUP.md](docs/TOUCHSCREEN_BRINGUP.md) |
| **Display & Mali-G610 Metal GPU** | `FydetabDisplay`, `FydetabVopDirect`, `Mali`, `NativeMaliMetal.addon` | ✅ Verified | **Boots to iPadOS 17.7.11 Home Screen & Settings** at 60 Hz VOP2 zero-copy direct scanout with Mesa 26.1 PanVK + fat-LTO `metal2vulkan` (8 MiB compiler stack isolation) |
| **Audio (Speakers & 3.5 mm Jack)** | `FydetabAudio` (`ES8323` `I2C7 0x11` + `I2S0`) + `hal/Evb10AudioPlugIn.c` | ✅ Verified (`boot-22..23`) | Stereo speakers (`GPIO4_A5`) and 3.5 mm headphones (`GPIO4_A4`) with 200 ms debounced `GPIO1_C0` hot-plug switching, 12.288 MHz MCLK, CoreAudio HAL plug-in bundled in `NativeMaliMetal.addon`, 0 underruns (`boot-23`: 501k frames) |
| **Hardware Volume Keys, Power, RTC & DVFS** | `FydetabPower` (`SARADC` ch1, `I2C5`/`I2C6`, `SPI2` RK806) + `FydetabHid` + `Rk3588DvfsBoard` | ✅ Verified (`boot-18..23`) | Hardware Vol+/Vol- via RK3588 SARADC v2 ch1 (`16..18 mV` / `415 mV` -> HID Consumer `0xE9`/`0xEA` -> live CoreAudio volume), SBS battery (`0x0b`), SC8886 charger status (`0x6b`), HYM8563 RTC (`0x51`), lock-free RK806 `DEV_OFF` shutdown, and `rk3588-dvfs=6` (A55 + dual-A76 + GPU) |
| **Wi-Fi / BT & Remaining Peripherals** | `FydetabWifi` (`AP6275P` PCIe), `UART9` BT, `PDM1` DMIC, `LIS2DW12` | 🚧 In Progress (Stage 3C) | `FydetabWifi` verifies AP6275P PCIe Gen1 x1 `L0` link (`14e4:449d`, `chipid 0x1042aae8`); Wi-Fi firmware load & NIC driver next (hardware map in [docs/hw-index/](docs/hw-index/)) |

---

## Repository Layout

```text
Fydetab_duo_iPadOS/
├── README.md                    # English documentation (default)
├── README.zh-CN.md              # Simplified Chinese documentation (简体中文)
├── AGENTS.md                    # Structured technical instructions for AI agents / LLMs
├── uefi-fydetabduo/             # EDK II UEFI board package for Fydetab Duo (CSOT 2.5K DSC + DarwinBoot)
│   ├── UniXNUFydetabDuo/        # Board DSC/FDF, CsotDsiPanel, DwMipiDsi2Lib override, UniXNUMemMapDxe
│   ├── build.sh                 # Builds idblock.bin, unixnu-fydetabduo_EFI.itb, 8 MiB UEFI disk image
│   └── .env.example             # Template for upstream edk2-rk3588 / UniXNU paths
├── UniXNU-fydetabduo/           # UniXNU schema v2 board repository (RK3588S / iPadOS 17.7.11)
│   ├── board.toml               # Board metadata, userdata layout, archives, text_fixups, boot-args, ADT
│   ├── configs/                 # fydetabduo_defconfig (Pass A) & fydetabduo_display_defconfig (Pass B)
│   ├── dts/fydetabduo.dts       # Board DTS (&emmc disabled, sdmmc@fe2c0000 enabled)
│   ├── hal/                     # Evb10Audio.driver CoreAudio HAL plug-in (Evb10AudioPlugIn.c + Info.plist)
│   ├── patches/xnu/             # Board XNU patches (sdmmc, RK806 halt/rootvnode, Asia/Shanghai tz, fairplayd)
│   ├── package/
│   │   ├── Rk3588Sdmmc/         # NativeSdmmc DW-MSHC driver + FYDELOG2 persistent ring logger + host unit test
│   │   ├── FydetabUsb/          # OHCI + GL852G Hub + 1c4f:007c magnetic folio HID driver
│   │   ├── FydetabPower/        # Himax HX83121A 400 kHz touch + SARADC Vol+/Vol- + SBS/SC8886 + HYM8563 + RK806 power-off
│   │   ├── FydetabAudio/        # Everest ES8323 (I2C7 0x11) + I2S0 audio driver with debounced jack hot-plug
│   │   ├── FydetabDisplay/      # NativeLegacyDisplay (1600x2560 @2x)
│   │   ├── FydetabVopDirect/    # Auto-detecting VOP2 IOMMU zero-copy scanout (32 MiB slots)
│   │   ├── FydetabHid/          # NativeHidInput (10-finger touch + keyboard + touchpad + Consumer Vol+/Vol- keys)
│   │   ├── Rk3588DvfsBoard.cpp  # Board DVFS rail definitions (RK806 + RK8602/RK8603) + touch boost hook
│   │   ├── FydetabWifi/         # AP6275P (BCM43752) PCIe Gen1 x1 link & ChipCommon probe
│   │   └── Mali/                # Cloned from Ken-u/Mali (Mali-G610 CSF kernel driver; see Downloads below)
│   ├── tests/                   # Host ASan/UBSan + plutil regression tests (test-launchd-disabled.py)
│   └── scripts/                 # Two-pass kernel build, Audio HAL builder, 4-gate ESP packager, SD/LAN flashers
├── docs/
│   ├── PITFALLS_AND_SOLUTIONS.md # Real-hardware RCA redlines & regression prevention checklist
│   ├── TOUCHSCREEN_BRINGUP.md   # Full Himax HX83121A TDDI bring-up & CruLib V0PLL root-cause guide
│   ├── hw-index/                # Authoritative Fydetab Duo bus, GPIO, interrupt & reference tree index
│   └── hw-live-dump/            # Real Fydetab Duo hardware dumps & golden FydeOS VOP2/DSI/DSC registers
└── scripts/                     # Hardware probing & Phase 1 microSD helpers
```

---

## Large Files & External Downloads

Large binary inputs, Apple IPSW archives, upstream source trees, and proprietary vendor firmware blobs are **never committed** to this repository. Obtain them using the exact pins below before building.

### 1. Upstream Repositories (Place under `./refs/`)

```bash
mkdir -p refs
git clone https://github.com/UniXNU/UniXNU.git refs/UniXNU && git -C refs/UniXNU checkout 733ec93c4b6e
git clone https://github.com/Ken-u/UniXNU-rk3588-common.git refs/UniXNU-rk3588-common && git -C refs/UniXNU-rk3588-common checkout 10df4ce8b58a
git clone --recurse-submodules https://github.com/edk2-porting/edk2-rk3588.git refs/edk2-rk3588 && git -C refs/edk2-rk3588 checkout 2f3f8265590f
git clone https://github.com/UniXNU/DarwinBoot.git refs/DarwinBoot && git -C refs/DarwinBoot checkout 28bf7aead2e1
# Mali-G610 kernel driver (placed inside UniXNU-fydetabduo/package/Mali, not committed because upstream is SHA-1):
git clone https://github.com/Ken-u/Mali.git UniXNU-fydetabduo/package/Mali && git -C UniXNU-fydetabduo/package/Mali checkout 7167b67ccb20
# Stage 3B MaliMetal userspace GPU stack (Mesa PanVK + metal2vulkan):
git clone https://github.com/Ken-u/MaliMetal.git refs/Ken-u-MaliMetal && git -C refs/Ken-u-MaliMetal checkout ed4d549635fe
```

### 2. Apple iPadOS 17.7.11 IPSW (~6.4 GiB)

- **Required file**: `iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw` (iPadOS **17.7.11**, build **21H461**, `arm64`, XNU `10063.141.1`)
- **Where to download**: Search `iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw` on [ipsw.me](https://ipsw.me) (iPad Pro 10.5" / 12.9" 2nd Gen — official Apple CDN `updates.cdn-apple.com`).
- **Verify archive integrity**:
  ```bash
  unzip -tq /path/to/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw
  ```
- Export its path as `UNIXNU_IPSW` before building.

### 3. Mali-G610 CSF Firmware (`mali_csffw.bin`, 274,432 bytes)

- **Expected SHA-256**: `8e7c821a55ca1c345cc79f61243616dd25fc35b81f090946f302886d67712df5`
- **Where to obtain**: Copy directly from your own Fydetab Duo while booted into FydeOS/Linux (`/lib/firmware/mali_csffw.bin` or `/lib/firmware/arm/mali/arch10.8/mali_csffw.bin`) or the Rockchip Android vendor tree (`vendor/rockchip/common/gpu/MaliG610/firmware/mali_csffw.bin`).
- **Where to place**:
  ```bash
  mkdir -p .cache/firmware UniXNU-fydetabduo/.cache/firmware
  cp /path/to/mali_csffw.bin .cache/firmware/mali_csffw.bin
  cp /path/to/mali_csffw.bin UniXNU-fydetabduo/.cache/firmware/mali_csffw.bin
  shasum -a 256 .cache/firmware/mali_csffw.bin
  ```

### 4. Linux Cross-Build Toolchain (`/opt/unixnu-linux`)

On an Ubuntu 24.04 ARM64/x86_64 host or VM (e.g., OrbStack on Apple Silicon), install the UniXNU Linux toolchain (`clang-24`, `ld64`, `mig`, `iig`, `lzfse`, `xcrun`, `plutil`, `codesign`) and standard build tools:

```bash
sudo apt-get update && sudo apt-get install -y \
  git python3 python3-pip build-essential clang lld llvm bison flex \
  device-tree-compiler mtools dosfstools rsync unzip cmake ninja-build uuid-dev acpica-tools
python3 refs/UniXNU/scripts/linux/setup-toolchain.py --prefix /opt/unixnu-linux
```

For **Stage 3B (`NativeMaliMetal.addon`)**, also install Ubuntu 24.04's LLVM/Clang 20 + SPIR-V packages (`clang-20 lld-20 llvm-20-dev libclang-20-dev libclc-20-dev libllvmspirvlib-20-dev llvm-spirv-20 spirv-headers spirv-tools glslang-dev glslang-tools libdrm-dev python3-venv python3-mako python3-yaml python3-ply`), `iPhoneOS16.5.sdk`, AOSP `mesa3d` (`875160ed`), and Rust (`aarch64-apple-ios`) + `steelbrain/metal2vulkan` (`720ef1ce9ae2a2068999a8675717418b9416283e`).

> **Storage Tip (macOS hosts)**: XNU build trees + IPSW + the 8.74 GiB `userdata-root.img` need ~35–40 GiB of **case-sensitive** storage. On macOS, create a case-sensitive APFS sparsebundle on an external SSD (`hdiutil create -size 120g -type SPARSEBUNDLE -fs "Case-sensitive APFS" -volname UnixnuWork ...`) and set `UNIXNU_OUT=/Volumes/UnixnuWork/out`.

---

## Build Instructions

### Step 1: Build UEFI Firmware (`uefi-fydetabduo`)

```bash
cp uefi-fydetabduo/.env.example uefi-fydetabduo/.env
# Edit uefi-fydetabduo/.env if your paths differ
cd uefi-fydetabduo && ./build.sh
# Outputs:
#   uefi-fydetabduo/out/idblock.bin
#   uefi-fydetabduo/out/unixnu-fydetabduo_EFI.itb
```

### Step 2: Build XNU Kernel (Two-Pass: Console Pass A → Display + HID + Mali Pass B)

```bash
cp UniXNU-fydetabduo/local.toml.example UniXNU-fydetabduo/local.toml
export PATH="/opt/unixnu-linux/bin:/opt/unixnu-linux/llvm/bin:/opt/unixnu-linux/XcodeDefault.xctoolchain/usr/bin:$PATH"
export UNIXNU_LLVM_OBJCOPY=/usr/bin/llvm-objcopy
export UNIXNU_IPSW=/path/to/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw
export UNIXNU_OUT=/path/to/case-sensitive/out

# Pass A only (console + microSD + folio keyboard):
#   DISPLAY_BUILD=0 UniXNU-fydetabduo/scripts/build-fydetabduo-kernel.sh
# Full two-pass build (Pass A -> Pass B display + HID + VOP2 direct + Mali-G610):
UniXNU-fydetabduo/scripts/build-fydetabduo-kernel.sh
```

### Step 3: Build `userdata-root.img` (~8.74 GiB), TrustCache, Data Seed & 256 MiB ESP Payload

1. **Extract OS + SystemOS `userdata-root.img`** (runs once; never needs re-flashing for kernel iterations):
   ```bash
   cd refs/UniXNU
   ./unixnu build userdata -D ../../UniXNU-fydetabduo --out "$UNIXNU_OUT" --ipsw "$UNIXNU_IPSW"
   ```
2. **Build `Evb10Audio.driver` HAL plug-in & prepare 3-binary Owner TrustCache + Data seed**:
   - Without GPU/audio addons: use `original-static-system.bundle` (SHA-256 `7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7`).
   - With Stage 3B/3C `NativeMaliMetal.addon` + `Evb10Audio.driver`: build and merge the audio HAL plug-in + 3-binary owner TrustCache (`NativeMaliMetal`, `libvulkan_panfrost.dylib`, `Evb10Audio`, 4 KiB `page_shift=12` checked) via:
     ```bash
     python3 UniXNU-fydetabduo/scripts/build-fydetabduo-audio-hal.py
     ```
     (which stages macOS CoreAudio headers on the host before invoking `clang-20` inside Linux, merges `audio.addon` into `NativeMaliMetal.addon`, and updates `trust_cache_sha256` in `UniXNU-fydetabduo/board.toml`).
   - Create a trimmed 2048 MiB raw APFS Data seed (`owner-data-2048.trim.img`, volume UUID `3E8C2B1A-5D47-4F90-A6C3-9B1D7E0F2A48`, verified with `fsck_apfs -n` on macOS).
3. **Package the 256 MiB ESP via the 4-Gate packager** (never call bare `./unixnu build payload` directly):
   ```bash
   UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh --publish
   ```
   This enforces FAT32 payload completeness (Gate 1), `NGPUADD2` GPU + `Evb10Audio.driver` bundle validation (Gate 1b), cryptographic `payload.json` SHA-256 matches (Gate 2), ADT `fyde,fydetab-duo` / `home-button-type=2` checks (Gate 3), and `unixnu.toml` menu variants `< 1000` bytes (Gate 4).

---

## Zero-Brick microSD Partition Layout & Flashing

> **SAFETY WARNING**: Never write to `/dev/mmcblk0` (the internal 256 GiB eMMC holding FydeOS). All flash scripts in this repo refuse to run unless `/sys/block/mmcblk1/device/type == SD`. Removing the microSD card immediately boots stock FydeOS unchanged.

| Region / Partition | LBA Range (512 B sectors) | Size | Contents |
| --- | --- | --- | --- |
| Rockchip SPL | `64 .. 2047` | ~1 MiB | `idblock.bin` |
| Part 1 `uboot` | `2048 .. 18431` | 8 MiB | `unixnu-fydetabduo_EFI.itb` + UEFI NV store @ LBA `15872` |
| Part 2 `ESP` | `20480 .. 544767` | 256 MiB | FAT32 UniXNU payload (`kernel.macho`, `.gpuaddon`, `.trustcache`, ADT, `unixnu.toml`) |
| Part 3 `userdata` | `544768 .. 134762495` | 64 GiB | `userdata-root.img` (`SHNGROOT`: `OS` + `SystemOS`) + persistent 2 GiB APFS Data window at end |

### Option A: Direct microSD Flash via USB Card Reader (macOS / Linux)

```bash
# Build 266 MiB boot head (GPT + idblock + UEFI FIT + 256 MiB ESP) and flash to a >=128 GiB microSD:
UniXNU-fydetabduo/scripts/flash-fydetab-sd.sh --build-sd-head
UniXNU-fydetabduo/scripts/flash-fydetab-sd.sh /dev/diskN
```

### Option B: Zero-Reader LAN Streaming Flash (Directly from FydeOS on the Tablet)

No microSD card reader required! Serve `fydeos-lan-flash-sd.sh` (`/p2-flash.sh`), the 266 MiB boot head (`/p2-boot.img`), the 256 MiB ESP (`/p2-esp.img`), and `userdata-root.img` (`/p2-userdata.img`) over HTTP from your build machine, then run on the Fydetab Duo in FydeOS (`Ctrl+Alt+T` → `shell`):

```bash
# First-time full write (GPT + UEFI + ESP + 8.74 GiB userdata):
curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 full

# Subsequent kernel/driver iterations (~10 seconds, updates 256 MiB ESP only):
curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 esp
sudo reboot
```

---

## Credits & Licenses

Built on the work of [UniXNU](https://github.com/UniXNU/UniXNU), [Ken-u's RK3588 ports](https://github.com/Ken-u) (`UniXNU-rk3588-common`, `UniXNU-orangepi5`, `UniXNU-evb10`, `Mali`, `MaliMetal`), and [edk2-rk3588](https://github.com/edk2-porting/edk2-rk3588). Repository license: see [LICENSE](LICENSE) (individual driver files carry their respective SPDX headers, e.g. `BSD-2-Clause-Patent`).
