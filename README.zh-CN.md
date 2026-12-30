# Fydetab Duo iPadOS 移植工程（UniXNU / RK3588S）

[English](README.md) | **简体中文**

本项目基于 [UniXNU](https://github.com/UniXNU/UniXNU) 与 [edk2-rk3588](https://github.com/edk2-porting/edk2-rk3588)，将 **iPadOS 17.7.11（21H461，`arm64`，XNU 10063.141.1）** 移植到 **Fyde Innovations Fydetab Duo**（`RK3588S`、8 GiB LPDDR4X、12.35 寸 1600×2560 CSOT MIPI DSI 1/3 DSC 屏幕、磁吸键盘与触控板），并且 **100% 运行在可插拔 microSD 卡上**，严格禁用并零触碰机身内置的 256 GiB eMMC（保留原厂 FydeOS，拔卡即恢复）。

> **🤖 给 AI Agent / 大模型的一句话提示词**
>
> 将下面这句话直接复制给任意编程 Agent（Claude Code、Codex、Antigravity、Cursor 等），即可自动拉取依赖、完成编译并安全指导你刷写启动：
>
> ```text
> Clone https://github.com/saltedfisholdxu/Fydetab_duo_iPadOS.git，先阅读 README.md、README.zh-CN.md 和 AGENTS.md，按「大文件与外部依赖下载」章节拉齐所有上游仓库（含 Ken-u/Mali 与 Ken-u/MaliMetal）和外部大文件，严禁触碰机身内置 eMMC（/dev/mmcblk0），编译 UEFI 固件、UniXNU 内核、Stage 3B NativeMaliMetal.addon 及 payload/userdata 镜像，并一步步指导我刷写和启动可插拔 microSD 卡（仅限 /dev/mmcblk1 且 type=SD）。
> ```

---

## 当前进展与验证范围

| 子系统 | 驱动 / 组件 | 状态 | 验证结果与限制 |
| --- | --- | --- | --- |
| **UEFI 与 2.5K 屏幕** | `uefi-fydetabduo`（`CsotDsiPanel`、`DwMipiDsi2Lib` 与 `Vop2Dxe` 覆盖） | ✅ 已验证 | EL1 交接正常，1600×2560 线性 BGRX8888 GOP（`0xE6C20000`），纯整数 `275.000 MHz` `V0PLL`（`1100 MHz / 4`），40 kHz PWM14 背光，4 GiB 以上连续 4096 MiB 内存，DarwinBoot 菜单支持磁吸键盘选择 |
| **XNU 内核、SMP 与系统修复** | `xnu-10063.141.1` + `ArmCpu`（`smp=1`、`cpumask=31`）+ 板级补丁 | ✅ 已验证（`boot-18..21`） | 4× Cortex-A76 + 启动 Cortex-A55 全部上线（`evb10: smp running 4 conduit 1`），滑动关机零 panic（`RB_HALT` → 无锁 RK806 SPI2 `DEV_OFF`），默认北京时间 `Asia/Shanghai`，禁用 `com.apple.fairplayd.A2` 修复「设置 → 名称」点完成卡死，4 条 UIKitCore 竖屏软键盘对齐 `text_fixups` |
| **microSD 根存储与日志** | `UniXNU-fydetabduo/package/Rk3588Sdmmc`（`0xFE2C0000`） | ✅ 已验证 | 4-bit DW-MSHC v2.70a + 512 MiB `FYDELOG2` 持久化环形内核日志；持久化 2 GiB APFS Data 卷；DTS 内严格禁用机身 eMMC（`0xFE2E0000`） |
| **磁吸键盘与触控板** | `UniXNU-fydetabduo/package/FydetabUsb`（`0xFC8C0000`）+ `FydetabHid` | ✅ 已验证 | 拉高 `POGO_EN_SOC`（`GPIO0_D0`），完成 EHCI→OHCI 交接，枚举 `GL852G`（`05e3:0610`）Hub，轮询 `1c4f:007c` 键盘 + 触控板 + Home 键（`errors=0`） |
| **In-Cell 触摸屏** | `FydetabPower`（`I2C4 0x48` HX83121A，400 kHz，prio 92）+ `FydetabHid` + `Vop2Dxe` | ✅ 已验证（`boot-15..23`） | 纯整数 `275.000 MHz` `V0PLL` + `LP2HS=0x8dd26` + `VIDEO_MODE` 后释放 `TP_RST` 解锁双芯片 TDDI 级联（`eb0=0x4 ok`，10 指 HID 触控与边缘手势，400 kHz 快速模式并带 100 kHz 自动回退）；详见 [docs/TOUCHSCREEN_BRINGUP.md](docs/TOUCHSCREEN_BRINGUP.md) |
| **显示与 Mali-G610 Metal GPU** | `FydetabDisplay`、`FydetabVopDirect`、`Mali`、`NativeMaliMetal.addon` | ✅ 已验证 | **稳定进入 iPadOS 17.7.11 主屏幕与设置**，60 Hz VOP2 零拷贝直扫 + Mesa 26.1 PanVK + fat-LTO `metal2vulkan`（8 MiB 独立编译线程栈隔离） |
| **音频（扬声器与 3.5 mm 耳机）** | `FydetabAudio`（`ES8323` `I2C7 0x11` + `I2S0`）+ `hal/Evb10AudioPlugIn.c` | ✅ 已验证（`boot-22..23`） | 立体声扬声器（`GPIO4_A5`）与 3.5 mm 耳机（`GPIO4_A4`）支持 `GPIO1_C0` 200 ms 去抖热插拔切换，12.288 MHz MCLK，CoreAudio HAL 插件合入 `NativeMaliMetal.addon`，实机零欠载（`boot-23` 50.1 万帧） |
| **实体音量键、电源、RTC 与 DVFS** | `FydetabPower`（`SARADC` ch1、`I2C5`/`I2C6`、`SPI2` RK806）+ `FydetabHid` + `Rk3588DvfsBoard` | ✅ 已验证（`boot-18..23`） | RK3588 SARADC v2 ch1 实体音量加/减（`16..18 mV` / `415 mV` → HID Consumer `0xE9`/`0xEA` → CoreAudio 实时调音），SBS 电池（`0x0b`）、SC8886 充电状态（`0x6b`）、HYM8563 RTC（`0x51`）、无锁 RK806 `DEV_OFF` 断电、`rk3588-dvfs=6`（A55 + 双 A76 + GPU） |
| **Wi-Fi** | `FydetabWifi` · AP6275P PCIe Gen1 x1（`WifiLqm.h` ioctl 386/57/18） | ✅ 双向收发已验证，`boot-78` 图标正常 | `boot-72` 满格，`boot-76` 一格，两次 LQM 查询都成功。`boot-78` 内核接受了 −56 至 −52 dBm 的 RSSI 通知（事件 39）。这次实测无法单独确认事件 39 对图标的影响。 |
| **自动旋转、合盖与背光** | `LIS2DW12` · 霍尔 `GPIO0_D3` · `PWM14` | ✅ 已验证（`boot-47`、`boot-62`） | 原生 10 Hz 纯加速度计旋屏、横竖屏软键盘完整显示、合盖熄屏/唤醒、防 `512→0` 熄屏锁死与充电亮灭灯 |
| **内置数字麦克风** | [PDM1 与 CoreAudio](docs/PDM_MICROPHONE.md) | ⚠️ `boot-56` 和 `boot-64` 采集成功，Safari 录音仍失败 | `boot-56` 在 16× 增益下测得人声比安静时高 14.6 dB。`boot-78` 关闭了蓝牙，先录屏再测 Web Dictaphone，仍无波形、未能生成可用片段。Safari GPU 连接期间 10 次 HAL 统计全零。未测 WebRTC 音量计。 |
| **系统录屏** | [RKVENC0 + AppleAVE2Driver + QuartzCore GPU 克隆](docs/SCREEN_RECORDING.md) | ⚠️ 「照片」可见，播放转圈 | `boot-73`、`boot-76`、`boot-78` 分别编码 43、40、66 帧。`boot-78` 约两分钟后能在「照片」看到录屏，点开一直转圈。本次日志未再出现 `boot-76` 中 Jetsam 终止 `mediaplaybackd` 的记录。 |
| **蓝牙** | [AP6275P UART9 + BCM4362A2 + UART.SK](docs/BLUETOOTH_BRINGUP.md) | ✅ 已验证手机配对（`boot-73`） | PatchRAM 耗时 1.39 s，认证、SSP 和加密建链成功。14 次 Inquiry 命令和 6 次 Inquiry Complete 事件不足以解释首次发现慢的原因。蓝牙音频尚未验证。 |

---

## 仓库目录结构

```text
Fydetab_duo_iPadOS/
├── README.md                    # 英文主文档（默认）
├── README.zh-CN.md              # 简体中文文档（本文档）
├── AGENTS.md                    # 面向 AI Agent / 大模型的工程约束与硬件速查
├── uefi-fydetabduo/             # Fydetab Duo 专属 EDK II UEFI 板级包（CSOT 2.5K DSC + DarwinBoot）
│   ├── UniXNUFydetabDuo/        # 板级 DSC/FDF、CsotDsiPanel、DwMipiDsi2Lib 覆盖、UniXNUMemMapDxe
│   ├── build.sh                 # 编译 idblock.bin、unixnu-fydetabduo_EFI.itb 与 8 MiB UEFI 镜像
│   └── .env.example             # 上游 edk2-rk3588 / UniXNU 路径配置模板
├── UniXNU-fydetabduo/           # UniXNU schema v2 板级仓库（RK3588S / iPadOS 17.7.11）
│   ├── board.toml               # 板级配置、userdata 分区表、内核归档、text_fixups、启动参数与 ADT
│   ├── configs/                 # fydetabduo_defconfig（Pass A）与 fydetabduo_display_defconfig（Pass B）
│   ├── dts/fydetabduo.dts       # 板级设备树（禁用 &emmc，仅启用 sdmmc@fe2c0000）
│   ├── hal/                     # Evb10Audio.driver CoreAudio HAL 插件（Evb10AudioPlugIn.c + Info.plist）
│   ├── patches/xnu/             # 板级 XNU 补丁（sdmmc、RK806 关机/rootvnode、北京时间、fairplayd）
│   ├── package/
│   │   ├── Rk3588Sdmmc/         # NativeSdmmc DW-MSHC 驱动 + FYDELOG2 持久化环形日志 + 宿主机单测
│   │   ├── FydetabUsb/          # OHCI + GL852G Hub + 1c4f:007c 磁吸键鼠 HID 驱动
│   │   ├── FydetabPower/        # Himax HX83121A 400 kHz 触控 + SARADC 音量键 + SBS/SC8886 + HYM8563 + RK806 关机
│   │   ├── FydetabAudio/        # 顺芯 ES8323（I2C7 0x11）+ I2S0 音频驱动与耳机热插拔切换
│   │   ├── FydetabBluetooth/    # AP6275P UART9、BCM4362A2 RAM 补丁与 UART.SK 传输
│   │   ├── FydetabVenc/         # RKVENC0 与 21H461 VideoToolbox 的 AVE2 接口
│   │   ├── FydetabDisplay/      # NativeLegacyDisplay（1600×2560 @2x）
│   │   ├── FydetabVopDirect/    # 自动探测 VOP2 IOMMU 零拷贝直扫（32 MiB 槽位）
│   │   ├── FydetabHid/          # NativeHidInput（10 指触控 + 键盘 + 触控板 + Consumer 音量键）
│   │   ├── Rk3588DvfsBoard.cpp  # 板级 DVFS 供电轨定义（RK806 + RK8602/RK8603）与触控提频钩子
│   │   ├── FydetabWifi/         # AP6275P（BCM43752）PCIe Gen1 x1 链路与 ChipCommon 探测
│   │   └── Mali/                # 从 Ken-u/Mali 克隆（Mali-G610 CSF 内核驱动，见下方下载说明）
│   ├── tests/                   # 宿主机 ASan/UBSan + plutil 回归测试（test-launchd-disabled.py）
│   └── scripts/                 # 两阶段内核构建、音频 HAL 构建、四重门禁 ESP 打包、SD/局域网刷机脚本
├── docs/
│   ├── PITFALLS_AND_SOLUTIONS.md # 实机踩坑复盘红线与防回归检查清单
│   ├── TOUCHSCREEN_BRINGUP.md   # Himax HX83121A TDDI 点亮与 CruLib V0PLL 根因复盘
│   ├── hw-index/                # Fydetab Duo 权威总线、GPIO、中断与参考树索引
│   └── hw-live-dump/            # 实机硬件信息与 FydeOS 黄金 VOP2/DSI/DSC 寄存器快照
└── scripts/                     # 实机探测脚本与 Phase 1 microSD 辅助工具
```

---

## 大文件与外部依赖下载

大体积二进制、Apple IPSW 固件包、上游源码树和闭源厂商固件**绝不提交**到 Git 仓库。编译前请按下方精确版本拉取：

### 1. 上游依赖仓库（放至 `./refs/`）

```bash
mkdir -p refs
git clone https://github.com/UniXNU/UniXNU.git refs/UniXNU && git -C refs/UniXNU checkout 733ec93c4b6e
git clone https://github.com/Ken-u/UniXNU-rk3588-common.git refs/UniXNU-rk3588-common && git -C refs/UniXNU-rk3588-common checkout 10df4ce8b58a
git clone --recurse-submodules https://github.com/edk2-porting/edk2-rk3588.git refs/edk2-rk3588 && git -C refs/edk2-rk3588 checkout 2f3f8265590f
git clone https://github.com/UniXNU/DarwinBoot.git refs/DarwinBoot && git -C refs/DarwinBoot checkout 28bf7aead2e1
# Mali-G610 内核驱动（放至 UniXNU-fydetabduo/package/Mali，因本仓使用 SHA-256 格式不作为子模块提交）：
git clone https://github.com/Ken-u/Mali.git UniXNU-fydetabduo/package/Mali && git -C UniXNU-fydetabduo/package/Mali checkout 7167b67ccb20
# Stage 3B MaliMetal 用户态 GPU 栈（Mesa PanVK + metal2vulkan）：
git clone https://github.com/Ken-u/MaliMetal.git refs/Ken-u-MaliMetal && git -C refs/Ken-u-MaliMetal checkout ed4d549635fe
```

### 2. Apple iPadOS 17.7.11 IPSW（约 6.4 GiB）

- **所需文件**：`iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw`（iPadOS **17.7.11**，版本 **21H461**，`arm64`，XNU `10063.141.1`）
- **获取方式**：在 [ipsw.me](https://ipsw.me) 搜索 `iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw`（iPad Pro 10.5" / 12.9" 2nd Gen，Apple 官方 CDN `updates.cdn-apple.com`）。
- **校验完整性**：
  ```bash
  unzip -tq /path/to/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw
  ```
- 编译前通过环境变量 `UNIXNU_IPSW` 指定该文件路径。

### 3. Mali-G610 CSF 固件（`mali_csffw.bin`，274,432 字节）

- **期望 SHA-256**：`8e7c821a55ca1c345cc79f61243616dd25fc35b81f090946f302886d67712df5`
- **获取方式**：直接从你自己的 Fydetab Duo 原厂 FydeOS/Linux 系统中拷贝（`/lib/firmware/mali_csffw.bin` 或 `/lib/firmware/arm/mali/arch10.8/mali_csffw.bin`），或从 Rockchip Android vendor 树提取（`vendor/rockchip/common/gpu/MaliG610/firmware/mali_csffw.bin`）。
- **放置位置**：
  ```bash
  mkdir -p .cache/firmware UniXNU-fydetabduo/.cache/firmware
  cp /path/to/mali_csffw.bin .cache/firmware/mali_csffw.bin
  cp /path/to/mali_csffw.bin UniXNU-fydetabduo/.cache/firmware/mali_csffw.bin
  shasum -a 256 .cache/firmware/mali_csffw.bin
  ```

### 4. Linux 交叉编译工具链（`/opt/unixnu-linux`）

在 Ubuntu 24.04 ARM64/x86_64 宿主机或虚拟机（如 Apple Silicon 上的 OrbStack）中安装 UniXNU 工具链（`clang-24`、`ld64`、`mig`、`iig`、`lzfse`、`xcrun`、`plutil`、`codesign`）与常用构建依赖：

```bash
sudo apt-get update && sudo apt-get install -y \
  git python3 python3-pip build-essential clang lld llvm bison flex \
  device-tree-compiler mtools dosfstools rsync unzip cmake ninja-build uuid-dev acpica-tools
python3 refs/UniXNU/scripts/linux/setup-toolchain.py --prefix /opt/unixnu-linux
```

如需构建 **Stage 3B（`NativeMaliMetal.addon`）**，请额外安装 Ubuntu 24.04 的 LLVM/Clang 20 与 SPIR-V 套件（`clang-20 lld-20 llvm-20-dev libclang-20-dev libclc-20-dev libllvmspirvlib-20-dev llvm-spirv-20 spirv-headers spirv-tools glslang-dev glslang-tools libdrm-dev python3-venv python3-mako python3-yaml python3-ply`），并准备 `iPhoneOS16.5.sdk`、AOSP `mesa3d`（`875160ed`）与 Rust（`aarch64-apple-ios` 目标）+ `steelbrain/metal2vulkan`（`720ef1ce9ae2a2068999a8675717418b9416283e`）。

> **macOS 磁盘提示**：XNU 源码树 + IPSW + 8.74 GiB `userdata-root.img` 需要约 35–40 GiB **区分大小写**文件系统空间。建议在外置 SSD 上创建区分大小写的 APFS sparsebundle（`hdiutil create -size 120g -type SPARSEBUNDLE -fs "Case-sensitive APFS" -volname UnixnuWork ...`）并设置 `UNIXNU_OUT=/Volumes/UnixnuWork/out`。

---

## 编译步骤

### 第一步：编译 UEFI 固件（`uefi-fydetabduo`）

```bash
cp uefi-fydetabduo/.env.example uefi-fydetabduo/.env
# 若路径不同，请编辑 uefi-fydetabduo/.env
cd uefi-fydetabduo && ./build.sh
# 产物：
#   uefi-fydetabduo/out/idblock.bin
#   uefi-fydetabduo/out/unixnu-fydetabduo_EFI.itb
```

### 第二步：编译 XNU 内核（两阶段：Pass A 控制台 → Pass B 显示 + HID + Mali）

编译前将必需的蓝牙固件放到仓库根目录下的 `.cache/firmware/BCM4362A2.hcd`。构建脚本检查大小、SHA-256 和命令格式。固件内部标有 AP6398，和板载 AP6275P 的型号不同，实测前请先看[固件来源与兼容性说明](docs/BLUETOOTH_BRINGUP.md#required-firmware)。

编码驱动依赖 SoC 公共仓库 `core/mpp.lock` 锁定的 Rockchip MPP 源码。构建器首次运行时可下载并核对源码哈希。离线构建请将 `MPP` 指向已有源码目录，详见[编码器构建说明](docs/SCREEN_RECORDING.md#encoder-build)。

```bash
cp UniXNU-fydetabduo/local.toml.example UniXNU-fydetabduo/local.toml
export PATH="/opt/unixnu-linux/bin:/opt/unixnu-linux/llvm/bin:/opt/unixnu-linux/XcodeDefault.xctoolchain/usr/bin:$PATH"
export UNIXNU_LLVM_OBJCOPY=/usr/bin/llvm-objcopy
export UNIXNU_IPSW=/path/to/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw
export UNIXNU_OUT=/path/to/case-sensitive/out

# 仅编译 Pass A（纯文本控制台 + microSD + 磁吸键盘）：
#   DISPLAY_BUILD=0 UniXNU-fydetabduo/scripts/build-fydetabduo-kernel.sh
# 完整两阶段编译（Pass A -> Pass B 显示 + HID + VOP2 直扫 + Mali-G610）：
UniXNU-fydetabduo/scripts/build-fydetabduo-kernel.sh
```

### 第三步：生成 `userdata-root.img`（约 8.74 GiB）、TrustCache、Data 种子与 256 MiB ESP

1. **提取 OS + SystemOS `userdata-root.img`**（只需做一次，后续迭代内核无需重刷）：
   ```bash
   cd refs/UniXNU
   ./unixnu build userdata -D ../../UniXNU-fydetabduo --out "$UNIXNU_OUT" --ipsw "$UNIXNU_IPSW"
   ```
2. **构建音频 HAL、蓝牙启动程序和 Owner TrustCache，准备 Data 种子**
   - 准备 `original-static-system.bundle`（SHA-256 `7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7`）和 Stage 3B GPU 产物，在 macOS 宿主机的仓库根目录运行
     ```bash
     python3 UniXNU-fydetabduo/scripts/build-fydetabduo-audio-hal.py
     ```
     脚本交叉编译音频 HAL，合并 GPU 与音频插件后自动调用 `build-bluetooth-bootstrap.py`。[蓝牙构建步骤](docs/BLUETOOTH_BRINGUP.md#build-and-package)会在 `NativeMaliMetal`、`libvulkan_panfrost.dylib`、`Evb10Audio` 基础上加入板级 `BlueTool`，更新 `board.toml`，并生成打包所需的 `board.addon` 和包含四个可执行文件哈希的 `owner.bundle`。
   - 在 macOS 上准备裁剪后的 2048 MiB APFS Data 种子镜像（`owner-data-2048.trim.img`，卷 UUID `3E8C2B1A-5D47-4F90-A6C3-9B1D7E0F2A48`，并通过 `fsck_apfs -n` 校验）。
3. **通过四重门禁脚本打包 256 MiB ESP**（严禁裸跑 `./unixnu build payload`）：
   ```bash
   UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh --publish
   ```
   脚本会强制检查 FAT32 五大非空载荷（Gate 1）、`NGPUADD2` 中 GPU、音频、蓝牙条目及对应的 Owner 哈希（Gate 1b）、`payload.json` 四项 SHA-256（Gate 2）、ADT 板型、Home 键和蓝牙传输参数（Gate 3），并检查计入确认选项后的启动参数总长严格小于 1000 字节（Gate 4）。

   如需做[麦克风对照](docs/PDM_MICROPHONE.md#matched-controls-on-one-esp)，在上述打包命令前加 `FYDETAB_DIAG=mic`。双启动菜单第 9 项会从默认的 **PDM Raw 1x** 换成 **iPadOS (Mic A/B)**。

---

## 零变砖 microSD 分区规划与刷写

> **安全红线**：严禁向 `/dev/mmcblk0`（内置 256 GiB FydeOS eMMC）执行任何写操作。本仓库所有刷机脚本都会在打开设备前强制检查 `/sys/block/mmcblk1/device/type == SD`，拔掉 microSD 卡即可原封不动启动原厂 FydeOS。

| 区域 / 分区 | LBA 范围（512 B 扇区） | 大小 | 内容 |
| --- | --- | --- | --- |
| Rockchip SPL | `64 .. 2047` | ~1 MiB | `idblock.bin` |
| 分区 1 `uboot` | `2048 .. 18431` | 8 MiB | `unixnu-fydetabduo_EFI.itb` + UEFI NV 变量区（LBA `15872`） |
| 分区 2 `ESP` | `20480 .. 544767` | 256 MiB | FAT32 UniXNU 载荷（`kernel.macho`、`.gpuaddon`、`.trustcache`、ADT、`unixnu.toml`） |
| 分区 3 `userdata` | `544768 .. 134762495` | 64 GiB | `userdata-root.img`（`SHNGROOT`：`OS` + `SystemOS`）+ 末尾 2 GiB 持久化 APFS Data 窗口 |

### 已装双系统的 microSD 联测

**无需重新录屏。** 只测麦克风可沿用 `boot-78` 的卡。联测回放时，先更新一次 ESP，使用[修正了「照片」统计的版本](docs/SCREEN_RECORDING.md#boot-78-on-21h461)。后续对照使用同一版。

已装双系统的卡跳过下方首次刷写步骤。在可信局域网中，使用
[`serve-lan-flash.py --esp-only`](UniXNU-fydetabduo/scripts/serve-lan-flash.py)
提供的 `/esp`，只更新 microSD 的 256 MiB ESP，保留两套系统的 Data。
将 `<HOST_IP>` 替换为构建机的地址。等脚本确认写入和回读校验通过后再重启。

```bash
curl -fsS http://<HOST_IP>:18765/esp | sudo bash
```

1. 重新启动，选 **9 · iPadOS (Mic A/B)**。等半秒，从 **Cancel** 向下选 **VENC only**。避开 **6 · Reset Data**。断开耳机，关掉 Safari 恢复的麦克风标签页，暂不开「照片」。
2. 用 Safari 打开 [WebRTC 音量计](https://webrtc.github.io/samples/src/content/getusermedia/volume/)，按 **Start**，记下 **Instant** 是否随声音变化、麦克风指示和权限报错。若有 **Stop** 则按下，关闭标签页，**等 15 秒**。
3. 单独打开 [MDN Web Dictaphone](https://mdn.github.io/dom-examples/media/web-dictaphone/)，观察波形和按下 **Record** 后 **Stop** 能否点击，尝试[录制并回听一段简短测试词](docs/PDM_MICROPHONE.md#record-and-play-back-in-safari)。关闭标签页，**再等 15 秒**。
4. 最后打开[「照片」里的已有录屏](docs/SCREEN_RECORDING.md#trace-the-import-on-the-next-hardware-boot)，记下视频是否仍在、播放计时和画面是否前进。

如需对照，在同版内核上按相同顺序测麦克风。相对 **VENC only**，**9 → Both off** 只关闭 VENC，**2 · iPadOS (GUI + Log)** 只开启蓝牙。第 2 项也可单独测试[蓝牙发现和配对](docs/BLUETOOTH_BRINGUP.md#on-device-pairing-test)。第 1 项还会改变跟踪和 EFI 内存设置。

回到 FydeOS 后，单次启动用 `/log`，连续两次测试后用 `/logs` 回传。后者只取最近两次启动，中途启动 macOS 也会占一次。**VENC only** 的回执 `BT=off capture-trace=on VENC=on` 只确认启动参数。新增诊断记录计数和选定的进程、文件操作事件，不记录音视频、路径或设备地址。原始日志仅在可信局域网内传输，反馈现象时请勿附配对码或个人音视频。

```bash
curl -fsS http://<HOST_IP>:18765/log | sudo bash
```

在构建机的项目根目录运行 `python3 -B UniXNU-fydetabduo/scripts/analyze-peripheral-log.py .cache/hw-logs/latest.log` 查看摘要。若最近一次启动的是 macOS，将文件名换成对应的 iPadOS 日志。

### 方式 A：通过 USB 读卡器直刷 microSD（macOS / Linux）

```bash
# 生成 266 MiB 启动头部（GPT + idblock + UEFI FIT + 256 MiB ESP）并刷写到 >=128 GiB microSD 卡：
UniXNU-fydetabduo/scripts/flash-fydetab-sd.sh --build-sd-head
UniXNU-fydetabduo/scripts/flash-fydetab-sd.sh /dev/diskN
```

### 方式 B：免读卡器局域网流式直刷（直接在平板 FydeOS 中完成）

无需拆卡或 USB 读卡器！在编译机通过 HTTP 提供 `fydeos-lan-flash-sd.sh`（`/p2-flash.sh`）、266 MiB 启动头部（`/p2-boot.img`）、256 MiB ESP（`/p2-esp.img`）与 `userdata-root.img`（`/p2-userdata.img`），然后在平板 FydeOS 终端（`Ctrl+Alt+T` → `shell`）执行：

```bash
# 首次完整刷写（GPT + UEFI + ESP + 8.74 GiB userdata）：
curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 full

# 后续内核 / 驱动迭代热更新（仅更新 256 MiB ESP，约 10 秒）：
curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 esp
sudo reboot
```

---

## 致谢与协议

本项目基于 [UniXNU](https://github.com/UniXNU/UniXNU)、[Ken-u 的 RK3588 系列移植](https://github.com/Ken-u)（`UniXNU-rk3588-common`、`UniXNU-orangepi5`、`UniXNU-evb10`、`Mali`、`MaliMetal`）以及 [edk2-rk3588](https://github.com/edk2-porting/edk2-rk3588) 构建。开源协议详见 [LICENSE](LICENSE)（各独立驱动源码遵循文件头部的 SPDX 声明，如 `BSD-2-Clause-Patent`）。
