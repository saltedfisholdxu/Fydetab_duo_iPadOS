# Fydetab Duo Hardware Index

Consult this directory before writing or modifying any driver. Bus addresses, GPIOs, and interrupts documented here are authoritative for the Fyde Innovations Fydetab Duo (`RK3588S`) — do not guess from RK3588S SoC default pinctrl settings or copy pinouts from other RK3588 boards.

- Upstream reference repository inventory: [repos.md](repos.md)
- Per-device bus, GPIO, interrupt, and driver mapping: [devices.md](devices.md)
- Himax HX83121A touchscreen bring-up details: [../TOUCHSCREEN_BRINGUP.md](../TOUCHSCREEN_BRINGUP.md)

## Source Precedence

Several device trees exist for this board across kernel versions. Resolve conflicts in this order:

1. `refs/linux-fydetabduo` (`arch/arm64/boot/dts/rockchip/rk3588s-fydetab_duo.dts`, `linux-v6.12`, `d3afa2e`) — the newest actively maintained board DTS.
2. `refs/fydetab-duo-linux` (BredOS `noble`, `92d51aa`) — splits the same hardware across `rk3588s-tablet-12c.dtsi`, `rk3588s-12c.dtsi`, and `rk3588s-12c-rk806-single.dtsi`. Differences from 6.12 are called out explicitly in [devices.md](devices.md).
3. Hardware schematic and verified `uefi-fydetabduo` code for pins omitted from Linux DTS (e.g., pogo 5 V power enable `GPIO0_D0`).
4. `rk3588s.dtsi` default pinctrl is only the SoC reset baseline. Never use a SoC default where the board overrides it (e.g., UART2 on this board is `uart2m0`, not the `rk3588s.dtsi` `uart2m1` default).

Internal eMMC (`mmc@fe2e0000`) is enabled in Linux DTS but **strictly disabled** in this port so the onboard 256 GiB FydeOS storage is never touched.

## GPIO Numbering Convention

`RK_PxN`: `A = 0`, `B = 8`, `C = 16`, `D = 24`, plus `N`. In Linux `gpios = <&gpioB RK_PxN FLAG>`, `FLAG` is `GPIO_ACTIVE_*` (`0` = active-high, `1` = active-low), not an interrupt trigger type.

Global GPIO number = `bank * 32 + RK_PxN`. Example: `GPIO1_B5` = `32 + 13 = 45`.

## Relationship to Current Port Status

As of `boot-23`: UEFI 2.5K display (exact integer `275.000 MHz` `V0PLL`), iPadOS 17.7.11 Home Screen, Metal GPU acceleration (`NativeMaliMetal.addon`), Himax HX83121A 400 kHz touchscreen, portrait keyboard alignment, 0-panic slide-to-power-off (`RK806 DEV_OFF`), default `Asia/Shanghai` timezone, `fairplayd.A2` deadlock fix, ES8323/I2S0 stereo speakers & 3.5 mm jack hot-plug (`Evb10Audio.driver`), RK3588 SARADC ch1 hardware volume buttons, folio keyboard/touchpad/Home key, SBS battery, SC8886 charger status, HYM8563 RTC, RK3588 DVFS (`rk3588-dvfs=6`), and AP6275P PCIe link probe are all verified on real hardware.

Later hardware tests confirmed Wi-Fi traffic, automatic rotation and lid blanking.
The [PDM1 microphone](../PDM_MICROPHONE.md) and [UART9 Bluetooth probe](../BLUETOOTH_BRINGUP.md) share a diagnostic menu slot and have host test coverage. Board validation and fingerprint support remain open.
