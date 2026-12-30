# Peripheral & Bus Index

See [README.md](README.md) for GPIO numbering and source precedence. Below, **6.12** refers to `refs/linux-fydetabduo/arch/arm64/boot/dts/rockchip/rk3588s-fydetab_duo.dts`, and **noble** refers to `refs/fydetab-duo-linux` (`rk3588s-tablet-12c.dtsi` + `rk3588s-12c.dtsi`). Unless a difference is noted, both agree.

Controller base addresses come from `rk3588s.dtsi`. Interrupt numbers are GIC SPI numbers, not Linux virtual IRQ numbers.

## Bus Summary

| Bus | Pinctrl / Mode | Base Address | Board Pins | Attached Devices |
| --- | --- | --- | --- | --- |
| I2C0 | `i2c0m2` | `0xfd880000` | SCL `GPIO0_D1`, SDA `GPIO0_D2` | `RK860-2` (`0x42`, big cluster 0), `RK860-3` (`0x43`, big cluster 1) |
| I2C2 | SoC default `i2c2m0` | `0xfeaa0000` | SCL `GPIO0_B7`, SDA `GPIO0_C0` | `RK860-2` (`0x42`, NPU; board node keeps default pinctrl) |
| I2C3 | `i2c3m1` | `0xfeab0000` | SCL `GPIO3_B7`, SDA `GPIO3_C0` | `LIS2DW12` accelerometer (`0x19`) |
| I2C4 | `i2c4m3` | `0xfeac0000` | SCL `GPIO1_A3`, SDA `GPIO1_A2` | Himax `HX83121A` touch (`0x48`) |
| I2C5 | `i2c5m3` | `0xfead0000` | SCL `GPIO1_B6`, SDA `GPIO1_B7` | SBS smart battery (`0x0b`) |
| I2C6 | `i2c6m3` | `0xfec80000` | SCL `GPIO4_B1`, SDA `GPIO4_B0` | `HUSB311` (`0x4e`), `HYM8563` RTC (`0x51`), `PI3DPX1207C` (`0x50`), `SC8886` (`0x6b`); `KTD2151` (`0x3e`) disabled in DTS |
| I2C7 | `i2c7m0` | `0xfec90000` | SCL `GPIO1_D0`, SDA `GPIO1_D1` | `ES8388` / `ES8323` audio codec (`0x11`) |
| SPI2 | `spi2m2`, 1 MHz | `0xfeb20000` | CLK `GPIO0_A5`, MOSI `GPIO0_A6`, MISO `GPIO0_B3`, CS `GPIO0_B1`, IRQ `GPIO0_A7` (SPI 7, level-low) | `RK806` PMIC |
| SPI3 | `spi3m1`, 6 MHz, CPHA+CPOL | `0xfeb30000` | `spi3m1_pins` / `spi3m1_cs0` | Microarray fingerprint sensor |

All I2C addresses above are 7-bit. Schematics sometimes print 8-bit shifted addresses (e.g., `0x22` for ES8388 = `0x11 << 1`); drivers use the 7-bit address (`0x11`).

## Display

CSOT `PNC357DB1-4`, native portrait `1600x2560`, physical dimensions `166 mm x 266 mm`.

- **Interface**: `DSI0` (`dsi@fde20000`), 4 lanes, `rockchip,lane-rate = <676000>` (676 Mbps/lane), VESA DSC 1/3 (`slice-width = 1600`, `slice-height = 40`), RGB888.
- **Route**: `&dsi0_in_vp2` enabled (`VOP2 VP2 -> DSI0`); `&dsi1` and `mipi_dcphy1` disabled.
- **Timings**: Exact **`275.000 MHz`** pixel clock (`V0PLL` integer `1100 MHz / 4`, `k=0`, `CRU_MODE_CON00=0x155`, `CLKSEL_CON112=0x43`). `H: 1600 / 60 / 20 / 20`, `V: 2560 / 112 / 4 / 18`. Linux DTS sets `rotation = <90>`, whereas UEFI GOP must remain unrotated linear BGRX (`PcdDisplayRotationDefault = 0`).
- **Power-up order** (all active-high, matching the DTS `vin-supply` regulator chain):
  1. `vcc_lcd_en`: `GPIO4_A3`
  2. `vcc_avdd`: `GPIO3_A7` (+5.5 V)
  3. `vcc_avee`: `GPIO3_A6` (-5.5 V, panel `power-supply`)
- **Reset sequencing**:
  - `LCD_RST_N` (`GPIO3_C6`, active-high): driven HIGH and held (matching openFyde `panel-fydetab.c`, no extra low pulse before `0x11`/`0x29`).
  - `TP_RST` (`GPIO1_B4`, active-low reset): held LOW through the 57-command DCS init table (`0x11`/`0x29`) and released HIGH strictly *after* `DSI0` enters `VIDEO_MODE` with `DSI2_PHY_LP2HS_MAN_CFG = 0x8dd26`.
- **Backlight**: `PWM14` (`pwm@febf0020`), `pwm14m1` = `GPIO4_B2`, period `25000 ns` (`40 kHz`), `default-brightness-level = 200`.
- **In this repo**: `uefi-fydetabduo/UniXNUFydetabDuo/Library/RockchipPlatformLib/CsotDsiPanel.c`, `Override/DwMipiDsi2Lib/DwMipiDsi2Lib.c`, `Override/Vop2Dxe/Vop2Dxe.c`, and XNU VOP2 direct scanout (`FydetabVopDirect`).

## Touchscreen (Himax HX83121A)

- **Node**: `himax_ts@48`, compatible `himax,hxcommon`, `I2C4` address `0x48`.
- **Interrupt**: `GPIO1_B5` (`IRQ_TYPE_LEVEL_LOW`).
- **GPIOs**: `himax,irq-gpio = GPIO1_B5`, `himax,rst-gpio = GPIO1_B4` (both pulled up in `touch_gpio` pinctrl; electrical LOW on `GPIO1_B4` resets the MCU).
- **Coordinate range**: `0..1600` x `0..2560` (`report_type = 1`).
- **Linux reference drivers**: `drivers/input/touchscreen/hxchipset/himax_ic_HX83121.c` (6.12 / noble) and openFyde `himax_tp` (`013-add-hxchip-touchscreen-driver.patch`).
- **In this repo**: Working on real hardware (`boot-15`, upgraded to 400 kHz Fast Mode with 100 kHz fallback + priority 92 in `boot-18..23`). Implemented in `UniXNU-fydetabduo/package/FydetabPower/FydetabPower.cpp` (I2C4 master + HX83121A stack reader) and `UniXNU-fydetabduo/package/FydetabHid/NativeHidInput.cpp` (10-finger `IOHIDDevice` + edge-tip gesture wrapper). Full bring-up write-up: [../TOUCHSCREEN_BRINGUP.md](../TOUCHSCREEN_BRINGUP.md).

## Storage

### microSD (Active OS Storage)

- **Controller**: `mmc@fe2c0000`, compatible `rockchip,rk3588-dw-mshc`, SPI **203**, `fifo-depth = 0x100`.
- **Board config**: 4-bit, `max-frequency = 150 MHz`, `no-sdio`, `no-mmc`, `disable-wp`.
- **Power**: `vmmc-supply = vcc_3v3_sd_s0` (3.3 V fixed, enabled by `GPIO4_B4` active-high, `sdmmc_power_en`).
- **Card detect**: `cd-gpios = <&gpio0 RK_PA4 0>`, `800 ms` delay.
- **6.12 vs. noble differences**:
  - noble: `broken-cd`, no `sd-uhs-sdr104`, no `vqmmc-supply`.
  - 6.12: `sd-uhs-sdr104` enabled, `clock-frequency = 100 MHz`, `vqmmc-supply = vccio_sd_s0` (RK806 `PLDO_REG5`, 1.8 V–3.3 V).
  - UEFI `PcdRkSdmmcCardDetectBroken = TRUE` follows the noble convention.
- **4-bit bus width quirk**: openFyde `034-fix-fydetab-sd-card-speed.patch` clears bit 14 of `SYS_GRF` (`0xfd58c000`) offset `0x318` (`RK3588_SYS_GRF_SOC_CON6`, high-halfword write-mask) to disable JTAG multiplexing on SD pins.
- **In this repo**: `UniXNU-fydetabduo/package/Rk3588Sdmmc`.

### eMMC (Strictly Disabled — Do Not Touch)

- **Controller**: `mmc@fe2e0000`, compatible `rockchip,rk3588-dwcmshc`, SPI **205**, 8-bit HS400 1.8 V, `non-removable` (`/dev/mmcblk0` in Linux).
- Kept permanently disabled in `UniXNU-fydetabduo/dts/fydetabduo.dts` and `UniXNUFydetabDuo.dsc` (`RK_EMMC_ENABLE = FALSE`).

## Power Management

### RK806 PMIC

- `SPI2` CS0 (`0xfeb20000`), compatible `rockchip,rk806`, `spi-max-frequency = 1000000`, IRQ `GPIO0_A7` (level-low).
- Live FydeOS 6.12 leaves `RK806_SLEEP_CONFIG0 (0x62) = 0x88` (`PWRCTRL1_FUN = 0`, `GPIO0_A2` unclaimed) and powers off via SPI2 write `RK806_SYS_CFG3 (0x72) |= BIT(0)` (`DEV_OFF`). Verified 0-panic slide-to-power-off (`boot-18..23`) via pre-mapped lock-free `fydetab_backlight_off` + `fydetab_rk806_raw_rw` (`FydetabPower.cpp`) and `fydetab-rootvnode-cdir-ref.patch` / `fydetab-halt-system-off.patch` / `fydetab-halt-watchdog.patch`.
- Supplies GPU (`vdd_gpu_s0` = `DCDC_REG1`, 0.55–0.95 V) and little CPU cluster (`vdd_cpu_lit_s0` = `DCDC_REG2`, 0.55–0.95 V). Big CPU clusters use external I2C0 bucks.

### Big CPU & NPU Regulators

- `I2C0` `rk8602@42`: `vdd_cpu_big0_s0` (0.55–1.05 V, ramp 2.3 mV/us)
- `I2C0` `rk8603@43`: `vdd_cpu_big1_s0` (0.55–1.05 V, ramp 2.3 mV/us)
- `I2C2` `rk8602@42`: `vdd_npu_s0` (0.55–0.95 V; separate IC from `I2C0 0x42`)
- **In this repo**: `UniXNU-fydetabduo/package/Rk3588DvfsBoard.cpp` (`rk3588-dvfs=6`).

### Smart Battery

- `sbs-battery@b`, compatible `sbs,sbs-battery`, `I2C5` `0x0b` (standard SBS-1.1 protocol; requires forced 50–100 kHz SMBus `CLKDIV`).
- Charge LEDs: red `GPIO3_C1` (`sbs-5-000b-charging`), green `GPIO3_C2`.
- **In this repo**: `UniXNU-fydetabduo/package/FydetabPower/FydetabPower.cpp` (`FydetabBattery` `IOPMPowerSource`).

### USB-C PD & Charger (`I2C6`)

- `HUSB311` (`0x4e`, IRQ `GPIO0_C4` level-low): USB-C PD controller (Sink 5V/3A, 9V/3A, 20V/2.5A; Source 5V/3A).
- `SC8886` (`0x6b`, IRQ `GPIO0_D5` level-low, `otg-mode-en-gpios = GPIO4_A6` active-high): Buck-boost charger (status read in `FydetabPower.cpp`).
- `PI3DPX1207C` (`0x50`, SBU `GPIO4_A0`/`GPIO4_A1`): USB-C / DP Alt-Mode redriver.
- `KTD2151` (`0x3e`): `status = disabled` in DTS.

### RTC (`I2C6`)

- `HYM8563` (`0x51`, IRQ `GPIO0_B0` level-low): Real-time clock and 32.768 kHz external clock source for Wi-Fi/BT (`AP6275P`).
- **In this repo**: `FydetabPower.cpp` (`hym8563Read` / `hym8563Write` -> `armdt_platform_clock_register`).

## Audio (Verified on Real Hardware — `boot-22..23`)

Same codec and I2S bus as RK3588 EVB10, but **different board GPIOs** (WARNING: EVB10's `spk-con = GPIO4_A2` is Fydetab Duo's main `vcc_5v0` power rail — never toggle `GPIO4_A2` from audio code!):

- `ES8388` / `ES8323` (`0x11` on `I2C7`), `MCLK = mclkout_i2s0` (`12.288 MHz`, `mclk-fs = 256`), CPU DAI `i2s0_8ch` (`i2s@fe470000`), `PD_AUDIO` power domain enabled on demand, ES8323 `CHIPLOPOW1/2 (0x05/0x06)` cleared on init.
- Speaker amp enable: `GPIO4_A5` (active-high); headphone enable: `GPIO4_A4` (active-high); headphone detect: `GPIO1_C0` (active-low, 200 ms debounced live hot-plug); inline mic button: SARADC channel 3.
- Outputs: headphone `LOUT1`/`ROUT1`, speaker `LOUT2`/`ROUT2`.
- The [PDM1 microphone test](../PDM_MICROPHONE.md) uses `pdm1m1_clk1` on `GPIO1_B3` and `pdm1m1_sdi3` on `GPIO1_B2`. Both pins use function 2.
- **In this repo**: `UniXNU-fydetabduo/package/FydetabAudio/FydetabAudio.cpp`, `UniXNU-fydetabduo/hal/Evb10AudioPlugIn.c`, and `UniXNU-fydetabduo/scripts/build-fydetabduo-audio-hal.py` (merged into `NativeMaliMetal.addon` + verified by `pack-fydetabduo-esp.sh` Gate 1b & Gate 4).

## Wi-Fi & Bluetooth (`AP6275P` / `BCM43752A2`)

Wi-Fi is connected over **PCIe** (`pcie2x1l2`), **not SDIO** (`mmc@fe2d0000` is disabled on this board):

- **PCIe**: `pcie@fe190000` (`pcie2x1l2`, segment 4 in `edk2-rk3588`), SPI 253/252/251/250/249, `PERST#` `GPIO3_D1` (active-high), `combphy0_ps` enabled.
- **Wi-Fi control**: power enable `GPIO0_C7` (active-high), host wake `GPIO0_A0` (active-high, pull-down).
- [FydetabWifi](../../UniXNU-fydetabduo/package/FydetabWifi/) uses PCIe Gen1 x1 (`14e4:449d`, chip `0x1042aae8`). Firmware boot took 104 ms on `boot-47`, with link up and traffic in both directions.
- **Bluetooth** uses UART9 M2 at `0xfebc0000` with RX `GPIO3_D4`, TX `GPIO3_D5`, CTSn `GPIO3_D3` and RTSn `GPIO3_D2`. Power is `GPIO0_D4`, device wake is `GPIO0_C6` and host wake is `GPIO0_C5`. Both UART modes enable the shared 32.768 kHz HYM8563 clock output if disabled and preserve an active rate. D4 has a pull-up, so the driver holds it low when relinquishing a claimed UART.
- **Experimental native pairing** uses `fydetab-bt=2` in #2, `iPadOS (GUI + Log)`. The worker checks the BCM4362A2 ROM at 115,200 baud, loads a volatile patch and serves H4 over UART.SK at 1.5 Mbaud. Mode 1 runs only the ROM diagnostic. See the [firmware label caveat and on-device checks](../BLUETOOTH_BRINGUP.md) before testing. Pairing and low-power behavior remain unverified on the board.

## USB & Magnetic Folio Keyboard

- **USB-C**: `usbdrd_dwc3_0` + `usbdp_phy0` (USB3 + DP Alt-Mode) with HUSB311 role switch.
- **Magnetic Pogo Host**: `USB20_HOST1` (`0xfc880000` EHCI / `0xfc8c0000` OHCI) -> `GL852G` Hub (`05e3:0610`) -> Low-Speed `1c4f:007c` (If0 boot keyboard, If1 touchpad).
- **Pogo 5 V power enable**: `GPIO0_D0` (active-high; enabled in `RockchipPlatformLib.c:UsbPortPowerEnable()` and `FydetabUsb`).
- **Main 5 V rail**: `vcc_5v0` enabled by `GPIO4_A2`.

## GPU (`Mali-G610 MP4`)

- `gpu@fb000000` (size `0x200000`), interrupts SPI 94 (GPU), 93 (MMU), 92 (JOB), CSF firmware model.
- Supply: `vdd_gpu_s0` / `vdd_gpu_mem_s0` (RK806 `DCDC1`).
- Must use the exact 274,432-byte `mali_csffw.bin` (SHA-256 `8e7c821a...`) pinned by `Ken-u/Mali`, **not** the 266,240-byte `g18p0` blob from `Linux-for-Fydetab-Duo/mali-g610-firmware`.

## Debug UART

- `UART2` (`0xfeb50000`, SPI **333**, `reg-shift = 2`, `reg-io-width = 4`), `1.5 Mbaud`.
- Board overrides SoC default `uart2m1` to **`uart2m0`**: RX `GPIO0_B6`, TX `GPIO0_B5` (on-board level shifted to 3.3 V per schematic).

## Other Sensors & Keys

| Device | Bus / Channel | Pins | Notes |
| --- | --- | --- | --- |
| Volume Keys | `SARADC` ch 1 (`0xfec10000`) | Idle ~1798 mV; Vol+ ~16–18 mV (`<260 mV`), Vol- ~415 mV (`260..1150 mV`) | Verified (`boot-23`): `FydetabPower.cpp` `keysThread` -> `NativeHidInput` Report 2 (`0xE9`/`0xEA`) |
| Hall Sensor | `hall-mh248` | `GPIO0_D3` (both edges) | `hall-mh248-fyde` |
| Accelerometer | `I2C3` `0x19` (`lis2dw12`) | IRQ `GPIO1_D3` (level-low) | `i2c3m1` |
| Fingerprint | `SPI3` `madev@0` | IRQ `GPIO3_B0`, power `GPIO1_B0`, reset `GPIO3_B1` | `microarray,microarray-fp` |
| Camera Power | `cam_power` | `GPIO3_C5` (active-high) | Front camera on Pogo Hub USB `1bcf:28c4` |
| LTE Slot | `jw_io_control` | `GPIO3_A5`/`A0`/`A1`/`A4` | Optional module — do not toggle if absent |

## Active Driver Entry Points in This Repository

| Subsystem | Source Path |
| --- | --- |
| Panel power, DCS & DSI timing | `uefi-fydetabduo/UniXNUFydetabDuo/Library/RockchipPlatformLib/CsotDsiPanel.c`, `Override/DwMipiDsi2Lib/DwMipiDsi2Lib.c`, `Override/Vop2Dxe/Vop2Dxe.c` |
| Pogo power & PMIC init | `uefi-fydetabduo/UniXNUFydetabDuo/Library/RockchipPlatformLib/RockchipPlatformLib.c` |
| microSD & persistent `FYDELOG2` | `UniXNU-fydetabduo/package/Rk3588Sdmmc/NativeSdmmc.cpp` |
| Touchscreen, SARADC Vol Keys, Battery, Charger, RTC, RK806 Shutdown | `UniXNU-fydetabduo/package/FydetabPower/FydetabPower.cpp` |
| Touch / Keyboard / Touchpad / Consumer Vol HID | `UniXNU-fydetabduo/package/FydetabHid/NativeHidInput.cpp` |
| ES8323 / I2S0 Audio Driver & CoreAudio HAL | `UniXNU-fydetabduo/package/FydetabAudio/FydetabAudio.cpp`, `UniXNU-fydetabduo/hal/Evb10AudioPlugIn.c` |
| Folio OHCI + Hub USB | `UniXNU-fydetabduo/package/FydetabUsb/NativeUsb.cpp` |
| CPU / GPU DVFS rails | `UniXNU-fydetabduo/package/Rk3588DvfsBoard.cpp` |
| AP6275P PCIe probe | `UniXNU-fydetabduo/package/FydetabWifi/FydetabWifi.cpp` |
| AP6275P Bluetooth UART9, UART.SK and BlueTool bootstrap | `UniXNU-fydetabduo/package/FydetabBluetooth/`, `UniXNU-fydetabduo/hal/FydetabBluetoothBootstrap.c` |
| Mali-G610 CSF kernel driver | `UniXNU-fydetabduo/package/Mali/` (cloned from `Ken-u/Mali`) |
