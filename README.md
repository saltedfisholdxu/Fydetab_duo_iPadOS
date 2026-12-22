# Fydetab Duo iPadOS (UniXNU / RK3588S)

Porting **iPadOS 17.7.11 (21H461, `arm64`, XNU 10063.141.1)** onto the **Fyde Innovations Fydetab Duo** (`RK3588S`, 8 GiB LPDDR4X, 12.35" 1600×2560 CSOT MIPI DSI 1/3 DSC panel, magnetic folio keyboard/touchpad) using [UniXNU](https://github.com/UniXNU/UniXNU) and [edk2-rk3588](https://github.com/edk2-porting/edk2-rk3588) — running **100% from a removable microSD card** with the internal 256 GiB eMMC strictly disabled and untouched.

> **🤖 One-Line Prompt for AI Agents / LLMs**
>
> Copy and paste this single sentence to any coding agent (Claude Code, Codex, Antigravity, Cursor, etc.) to set up, build, and safely install this port on your Fydetab Duo:
>
> ```text
> Clone https://github.com/saltedfisholdxu/Fydetab_duo_iPadOS.git, read README.md and AGENTS.md first, fetch all required upstream repositories (including Ken-u/Mali) and large external inputs listed under "Large Files & External Downloads", build the UEFI firmware and UniXNU kernel/payload/userdata images without touching internal eMMC (/dev/mmcblk0), and guide me step-by-step to flash and boot the removable microSD card (/dev/mmcblk1, type=SD only).
> ```

---

## Current Status (Real Hardware Verified)

| Subsystem | Driver / Component | Status | Real-Hardware Observation |
| --- | --- | --- | --- |
| **UEFI & 2.5K Display** | `uefi-fydetabduo` (`CsotDsiPanel`, `DwMipiDsi2Lib` override, `Vop2Dxe`) | ✅ Verified | EL1 handoff, 1600×2560 linear BGRX8888 GOP (`0xE6C20000`), 40 kHz PWM14 backlight, 4096 MiB contiguous RAM above 4 GiB, folio keyboard works in DarwinBoot menu |
| **XNU Kernel & SMP** | `xnu-10063.141.1` + `ArmCpu` (`smp=1`, `cpumask=31`) | ✅ Verified | 4× Cortex-A76 + boot Cortex-A55 active (`evb10: smp running 4 conduit 1`), boots iPadOS 17.7.11 past PID 292 (`launchd`, `UserEventAgent`, `mediaserverd`, `bluetoothd`, `fairplayd.H2`) |
| **microSD Root Storage** | `UniXNU-fydetabduo/package/Rk3588Sdmmc` (`0xFE2C0000`) | ✅ Verified | 4-bit DW-MSHC v2.70a polled PIO; **4.33 GiB read across 262,719 requests with 0 errors**; all 53 dyld shared cache files hashed in 3.87 s; internal eMMC (`0xFE2E0000`) disabled in DTS |
| **Folio Keyboard & Touchpad** | `UniXNU-fydetabduo/package/FydetabUsb` (`0xFC8C0000`) | ✅ Verified | Asserts `POGO_EN_SOC` (`GPIO0_D0`), hands off EHCI→OHCI, traverses `GL852G` (`05e3:0610`) Hub, polls `1c4f:007c` keyboard + touchpad live (`kbd_seq=11 mouse_seq=316 errors=0`) |
| **Display + Native HID + Mali-G610 Kernel** | `FydetabDisplay`, `FydetabVopDirect`, `FydetabHid`, `Mali` | 🧪 Built & Audited | Pass B (`fydetabduo_display_defconfig`) compiles cleanly and passes all `IOStorageFamily` / `IOMobileGraphicsFamily` / `IOHIDFamily` ABI audits; awaiting live on-device test |
| **Mali-G610 Metal Userspace** | `NativeMaliMetal.addon` (Mesa PanVK + `metal2vulkan`) | 🚧 Planned (Stage 3B) | Required for full GPU-composited SpringBoard Lock Screen / Home Screen |
| **Touchscreen / Audio / Wi-Fi** | Himax (`I2C4 0x48`), ES8323 (`I2C7 0x11`), AP6275P (PCIe) | 🚧 Planned (Stage 3C) | Hardware registers & firmware inventory captured in `docs/hw-live-dump/` |

---

## Repository Layout

```text
Fydetab_duo_iPadOS/
├── README.md                    # This guide (setup, large downloads, build & flash)
├── AGENTS.md                    # Structured technical instructions for AI agents / LLMs
├── uefi-fydetabduo/             # EDK II UEFI board package for Fydetab Duo (CSOT 2.5K DSC + DarwinBoot)
│   ├── UniXNUFydetabDuo/        # Board DSC/FDF, CsotDsiPanel, DwMipiDsi2Lib override, UniXNUMemMapDxe
│   ├── build.sh                 # Builds idblock.bin, unixnu-fydetabduo_EFI.itb, 8 MiB UEFI disk image
│   └── .env.example             # Template for upstream edk2-rk3588 / UniXNU paths
├── UniXNU-fydetabduo/           # UniXNU schema v2 board repository (RK3588S / iPadOS 17.7.11)
│   ├── board.toml               # Board metadata, userdata layout, archives, boot-args, ADT properties
│   ├── configs/                 # fydetabduo_defconfig (Pass A) & fydetabduo_display_defconfig (Pass B)
│   ├── dts/fydetabduo.dts       # Board DTS (&emmc disabled, sdmmc@fe2c0000 enabled)
│   ├── patches/xnu/             # Board XNU patches (sdmmc personality + vendored evb10 userland hooks)
│   ├── package/
│   │   ├── Rk3588Sdmmc/         # NativeSdmmc DW-MSHC driver + host unit test
│   │   ├── FydetabUsb/          # OHCI + GL852G Hub + 1c4f:007c magnetic folio HID driver
│   │   ├── FydetabDisplay/      # NativeLegacyDisplay (1600x2560 @2x)
│   │   ├── FydetabVopDirect/    # Auto-detecting VOP2 IOMMU zero-copy scanout (32 MiB slots)
│   │   ├── FydetabHid/          # NativeHidInput (IOHIDFamily keyboard + touchpad mouse pointer)
│   │   └── Mali/                # Cloned from Ken-u/Mali (Mali-G610 CSF kernel driver; see Downloads below)
│   └── scripts/                 # Two-pass kernel build, ABI audits, GPT/SD flashers, LAN flasher
├── docs/hw-live-dump/           # Real Fydetab Duo hardware dumps & golden FydeOS VOP2/DSI/DSC registers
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
# Optional (for Stage 3B MaliMetal userspace GPU stack):
git clone https://github.com/Ken-u/MaliMetal.git refs/MaliMetal && git -C refs/MaliMetal checkout ed4d549635fe
```

### 2. Apple iPadOS 17.7.11 IPSW (~6.4 GiB)

- **Required file**: `iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw` (iPadOS **17.7.11**, build **21H461**, `arm64`, XNU `10063.141.1`)
- **Where to download**: Search `iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw` on [ipsw.me](https://ipsw.me) (iPad Pro 10.5" / 12.9" 2nd Gen — official Apple CDN link `updates.cdn-apple.com`).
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

### Step 2: Build XNU Kernel (Two-Pass: Console Pass A -> Display+HID+Mali Pass B)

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
2. **Prepare static TrustCache bundle** (`original-static-system.bundle`, SHA-256 `7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7`) and a **trimmed 2048 MiB raw APFS Data seed** (`owner-data-2048.trim.img`, volume UUID `3E8C2B1A-5D47-4F90-A6C3-9B1D7E0F2A48`, verified with `fsck_apfs -n` on macOS).
3. **Build 256 MiB ESP (`payload.img`) and add boot menu variants**:
   ```bash
   cd refs/UniXNU
   ./unixnu build payload -D ../../UniXNU-fydetabduo --out "$UNIXNU_OUT" --ipsw "$UNIXNU_IPSW" \
     --trust-cache /path/to/original-static-system.bundle \
     --data-ramdisk /path/to/owner-data-2048.trim.img \
     --unique-chip-id 0xF1DE7AB035880001
   python3 ../../UniXNU-fydetabduo/scripts/patch-fydetab-toml.py \
     "$UNIXNU_OUT/fydetabduo/ipados-17.7.11-21H461/fydetabduo_display/payload/payload.img" \
     --default xnu --timeout 8
   ```

---

## Zero-Brick microSD Partition Layout & Flashing

> **SAFETY WARNING**: Never write to `/dev/mmcblk0` (the internal 256 GiB eMMC holding FydeOS). All flash scripts in this repo refuse to run unless `/sys/block/mmcblk1/device/type == SD`. Removing the microSD card immediately boots stock FydeOS unchanged.

| Region / Partition | LBA Range (512 B sectors) | Size | Contents |
| --- | --- | --- | --- |
| Rockchip SPL | `64 .. 2047` | ~1 MiB | `idblock.bin` |
| Part 1 `uboot` | `2048 .. 18431` | 8 MiB | `unixnu-fydetabduo_EFI.itb` + UEFI NV store @ LBA `15872` |
| Part 2 `ESP` | `20480 .. 544767` | 256 MiB | FAT32 UniXNU payload (`kernel.macho`, ADT, trustcache, `unixnu.toml`) |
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
