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

## 当前进展（实机验证）

| 子系统 | 驱动 / 组件 | 状态 | 实机验证现象 |
| --- | --- | --- | --- |
| **UEFI 与 2.5K 屏幕** | `uefi-fydetabduo`（`CsotDsiPanel`、`DwMipiDsi2Lib` 覆盖、`Vop2Dxe`） | ✅ 已验证 | EL1 交接正常，1600×2560 线性 BGRX8888 GOP（`0xE6C20000`），40 kHz PWM14 背光，4 GiB 以上连续 4096 MiB 内存，DarwinBoot 菜单支持磁吸键盘选择 |
| **XNU 内核与多核 SMP** | `xnu-10063.141.1` + `ArmCpu`（`smp=1`、`cpumask=31`） | ✅ 已验证 | 4× Cortex-A76 大核 + 启动 Cortex-A55 小核全部上线（`evb10: smp running 4 conduit 1`），稳定拉起 iPadOS 17.7.11 用户态 |
| **microSD 根存储** | `UniXNU-fydetabduo/package/Rk3588Sdmmc`（`0xFE2C0000`） | ✅ 已验证 | 4-bit DW-MSHC v2.70a 轮询 PIO；**累计读取 4.33 GiB / 0 错误**，持久化 2 GiB APFS Data 卷已初始化；DTS 内禁用机身 eMMC（`0xFE2E0000`） |
| **磁吸键盘与触控板** | `UniXNU-fydetabduo/package/FydetabUsb`（`0xFC8C0000`）+ `FydetabHid` | ✅ 已验证 | 拉高 `POGO_EN_SOC`（`GPIO0_D0`），完成 EHCI→OHCI 交接，枚举 `GL852G`（`05e3:0610`）Hub，轮询 `1c4f:007c` 键盘与触控板（`errors=0`） |
| **显示与 iPadOS 图形界面** | `FydetabDisplay`、`FydetabVopDirect`、`Mali`（`mali_csffw.bin`） | ✅ 已验证 | **实机已成功点亮苹果 Logo 并进入完整的 1600×2560 iPadOS 17.7.11 锁屏界面**，VOP2 直扫零丢帧（`0` swap failures），Mali-G610 CSF 初始化正常 |
| **Mali-G610 Metal GPU 栈** | `NativeMaliMetal.addon`（Mesa 26.1 PanVK + Rust `metal2vulkan`） | 🧪 已编译打包 | 已交叉编译 `arm64-apple-ios17.0` 产物并封装 `NGPUADD2` + 4 KiB Owner TrustCache，Stage 3B 实机验证中 |
| **触屏 / 音频 / Wi-Fi** | Himax（`I2C4 0x48`）、ES8323（`I2C7 0x11`）、AP6275P（PCIe） | 🚧 规划中（Stage 3C） | 实机硬件寄存器与固件清单已归档于 [docs/hw-live-dump/](docs/hw-live-dump/) |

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
│   ├── board.toml               # 板级配置、userdata 分区表、内核归档清单、启动参数与 ADT 属性
│   ├── configs/                 # fydetabduo_defconfig（Pass A）与 fydetabduo_display_defconfig（Pass B）
│   ├── dts/fydetabduo.dts       # 板级设备树（禁用 &emmc，仅启用 sdmmc@fe2c0000）
│   ├── patches/xnu/             # 板级 XNU 补丁（sdmmc personality + evb10 用户态挂载钩子）
│   ├── package/
│   │   ├── Rk3588Sdmmc/         # NativeSdmmc DW-MSHC 驱动与宿主机单元测试
│   │   ├── FydetabUsb/          # OHCI + GL852G Hub + 1c4f:007c 磁吸键鼠 HID 驱动
│   │   ├── FydetabDisplay/      # NativeLegacyDisplay（1600×2560 @2x）
│   │   ├── FydetabVopDirect/    # 自动探测 VOP2 IOMMU 零拷贝直扫（32 MiB 槽位）
│   │   ├── FydetabHid/          # NativeHidInput（IOHIDFamily 键盘 + 触控板鼠标指针）
│   │   └── Mali/                # 从 Ken-u/Mali 克隆（Mali-G610 CSF 内核驱动，见下方下载说明）
│   └── scripts/                 # 两阶段内核构建、ABI 校验、TrustCache 打包、SD/局域网刷机脚本
├── docs/hw-live-dump/           # 实机硬件信息与 FydeOS 黄金 VOP2/DSI/DSC 寄存器快照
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
2. **准备 TrustCache 与 2048 MiB 裸 APFS Data 种子**：
   - 不含 GPU 插件（Phase 3A）：直接使用 `original-static-system.bundle`（SHA-256 `7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7`）。
   - 含 Stage 3B `NativeMaliMetal.addon`：使用 `UniXNU-fydetabduo/scripts/make-owner-trust-bundle.py` 生成自签 Owner TrustCache（校验 4 KiB `page_shift=12`），并将 SHA-256 写入 `UniXNU-fydetabduo/board.toml` 的 `trust_cache_sha256`。
   - 在 macOS 上准备裁剪后的 2048 MiB APFS Data 种子镜像（`owner-data-2048.trim.img`，卷 UUID `3E8C2B1A-5D47-4F90-A6C3-9B1D7E0F2A48`，并通过 `fsck_apfs -n` 校验）。
3. **打包 256 MiB ESP（`payload.img`）并写入多启动菜单项**：
   ```bash
   cd refs/UniXNU
   ./unixnu build payload -D ../../UniXNU-fydetabduo --out "$UNIXNU_OUT" --ipsw "$UNIXNU_IPSW" \
     --trust-cache /path/to/owner-mali-trust.bundle \
     --gpu-addon /path/to/NativeMaliMetal.addon \
     --data-ramdisk /path/to/owner-data-2048.trim.img \
     --unique-chip-id 0xF1DE7AB035880001
   python3 ../../UniXNU-fydetabduo/scripts/patch-fydetab-toml.py \
     "$UNIXNU_OUT/fydetabduo/ipados-17.7.11-21H461/fydetabduo_display/payload/payload.img" \
     --default xnu --timeout 8
   ```

---

## 零变砖 microSD 分区规划与刷写

> **安全红线**：严禁向 `/dev/mmcblk0`（内置 256 GiB FydeOS eMMC）执行任何写操作。本仓库所有刷机脚本都会在打开设备前强制检查 `/sys/block/mmcblk1/device/type == SD`，拔掉 microSD 卡即可原封不动启动原厂 FydeOS。

| 区域 / 分区 | LBA 范围（512 B 扇区） | 大小 | 内容 |
| --- | --- | --- | --- |
| Rockchip SPL | `64 .. 2047` | ~1 MiB | `idblock.bin` |
| 分区 1 `uboot` | `2048 .. 18431` | 8 MiB | `unixnu-fydetabduo_EFI.itb` + UEFI NV 变量区（LBA `15872`） |
| 分区 2 `ESP` | `20480 .. 544767` | 256 MiB | FAT32 UniXNU 载荷（`kernel.macho`、`.gpuaddon`、`.trustcache`、ADT、`unixnu.toml`） |
| 分区 3 `userdata` | `544768 .. 134762495` | 64 GiB | `userdata-root.img`（`SHNGROOT`：`OS` + `SystemOS`）+ 末尾 2 GiB 持久化 APFS Data 窗口 |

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
