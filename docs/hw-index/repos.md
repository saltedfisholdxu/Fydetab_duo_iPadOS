# Reference Repositories (`refs/`)

The `refs/` directory is git-ignored and holds local read-only reference checkouts (using `--filter=blob:none --depth 1` sparse checkouts for large Linux kernel trees so only board DTS and relevant drivers are fetched).

## Hardware & Board Reference Trees

| Local Path | Upstream | Branch / Pin | Relevant Contents |
| --- | --- | --- | --- |
| `refs/linux-fydetabduo` | [Linux-for-Fydetab-Duo/linux-fydetabduo](https://github.com/Linux-for-Fydetab-Duo/linux-fydetabduo) | `linux-v6.12` `d3afa2e` | `arch/arm64/boot/dts/rockchip`, `hxchipset`, `rtc-hym8563.c`, `sbs-battery.c`, `es8388.c`, `panthor` |
| `refs/linux-rockchip` | [Linux-for-Fydetab-Duo/linux-rockchip](https://github.com/Linux-for-Fydetab-Duo/linux-rockchip) | `noble-panthor` `166c40e` | Board DTS & `hxchipset` (source lineage of edk2 `rk3588s-fydetab-duo.dtb`) |
| `refs/fydetab-duo-linux` | [BredOS/linux-fydetab](https://github.com/BredOS/linux-fydetab) | `noble` `92d51aa` | Sparse: `rk3588s-tablet-12c.dtsi` + `hxchipset` |
| `refs/foundation-rk3588` | [openFyde/foundation-rk3588](https://github.com/openFyde/foundation-rk3588) | `r120-dev` `deeb900` | RK3588 chipset overlay (`013-add-hxchip-touchscreen-driver.patch`, `014-rockchip-dts-for-fydetab.patch`, `034-fix-fydetab-sd-card-speed.patch`) |
| `refs/overlay-fydetab_duo-openfyde` | [openFyde/overlay-fydetab_duo-openfyde](https://github.com/openFyde/overlay-fydetab_duo-openfyde) | `main` `8e05d95` | Board ebuilds, `init_himax_touchscreen.conf`, kernel config |
| `refs/overlay-fydetab_duo-openfyde-base` | [openFyde/overlay-fydetab_duo-openfyde-base](https://github.com/openFyde/overlay-fydetab_duo-openfyde-base) | `main` `3136d6f` | Base openFyde board overlay |
| `refs/fydetabduo-wiki` | [FydeOS/fydetabduo-wiki](https://github.com/FydeOS/fydetabduo-wiki) | `main` | Official board wiki source |
| `refs/fydetab-duo-hardware` | Local | — | Schematics, BOM, panel & folio keyboard datasheets |
| `refs/mali-g610-firmware` | [Linux-for-Fydetab-Duo/mali-g610-firmware](https://github.com/Linux-for-Fydetab-Duo/mali-g610-firmware) | `main` `eb5b7f3` | `g18p0/mali_csffw.bin` (266,240 B — **NOT** the blob pinned by `Ken-u/Mali`; do not overwrite `.cache/firmware/mali_csffw.bin`!) |

## Core Build & UniXNU Upstream Trees

| Local Path | Upstream | Pin | Purpose |
| --- | --- | --- | --- |
| `refs/edk2-rk3588` | [edk2-porting/edk2-rk3588](https://github.com/edk2-porting/edk2-rk3588) | `2f3f826` | EDK II UEFI base (`Platform/FydeInnovations/FydetabDuo/`) |
| `refs/UniXNU` | [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | `733ec93` | Build system and iPadOS 17.7.11 OS profile |
| `refs/UniXNU-rk3588-common` | [Ken-u/UniXNU-rk3588-common](https://github.com/Ken-u/UniXNU-rk3588-common) | `10df4ce` | Shared RK3588 CPU, GIC, UART, VOP2, DVFS, xHCI, codec drivers |
| `refs/UniXNU-evb10` | [Ken-u/UniXNU-evb10](https://github.com/Ken-u/UniXNU-evb10) | `8ae5c74` | Reference RK3588 board (ES8388 + DSI + Mali) |
| `refs/DarwinBoot` | [UniXNU/DarwinBoot](https://github.com/UniXNU/DarwinBoot) | `28bf7ae` | UEFI XNU bootloader |
| `refs/Ken-u-Mali` / `UniXNU-fydetabduo/package/Mali` | [Ken-u/Mali](https://github.com/Ken-u/Mali) | `7167b67` | Mali-G610 CSF kernel driver (requires 274,432-byte `mali_csffw.bin`, SHA-256 `8e7c821a...`) |
| `refs/Ken-u-MaliMetal` | [Ken-u/MaliMetal](https://github.com/Ken-u/MaliMetal) | `ed4d549` | Mesa PanVK + Rust `metal2vulkan` userspace Metal stack |

## Quick Lookup by Subsystem

| Subsystem | Start Here |
| --- | --- |
| **Touchscreen** | [../TOUCHSCREEN_BRINGUP.md](../TOUCHSCREEN_BRINGUP.md), [devices.md](devices.md), `refs/linux-fydetabduo/drivers/input/touchscreen/hxchipset/himax_ic_HX83121.c` |
| **Display & Clocks** | `uefi-fydetabduo/UniXNUFydetabDuo/Override/Vop2Dxe/Vop2Dxe.c`, `Override/DwMipiDsi2Lib/DwMipiDsi2Lib.c`, `Library/RockchipPlatformLib/CsotDsiPanel.c` |
| **microSD** | [devices.md](devices.md) (`SYS_GRF` bit 14 quirk in `034-fix-fydetab-sd-card-speed.patch`) |
| **Battery / RTC / Charger** | [devices.md](devices.md) (`I2C5` SBS, `I2C6` HYM8563 + SC8886) |
| **Audio** | `refs/UniXNU-evb10` ES8388 driver + Fydetab Duo GPIO overrides in [devices.md](devices.md) |
| **Wi-Fi / BT** | [devices.md](devices.md) (`AP6275P` on PCIe `pcie2x1l2` + `UART9` BT — do not copy EVB10 SDIO Wi-Fi) |
| **GPU** | `UniXNU-fydetabduo/package/Mali/` + 274,432-byte `mali_csffw.bin` (`8e7c821a...`) |
