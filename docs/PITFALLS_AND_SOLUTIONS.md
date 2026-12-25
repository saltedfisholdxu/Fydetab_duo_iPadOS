# Fydetab Duo iPadOS 17.7.11 — 踩坑复盘红线与待克问题工程方案

> 更新日期：2026-12-25
> 当前真机状态（`boot-23` 验证通过）：UEFI → UniXNU → iPadOS 17.7.11 稳定启动，60 Hz VOP2 直扫 + Mali-G610 Metal 硬件加速、Himax `HX83121A` 10 指触控（400 kHz / prio 92）、竖屏软键盘对齐、北京时间默认时区、`Settings → Name` 正常修改、滑动关机零 panic 断电（RK806 `DEV_OFF`）、`ES8323` 扬声器/3.5 mm 耳机热插拔音频（零欠载）、RK3588 SARADC 实体音量键、Pogo 键盘/触控板/Home 键、SBS 电池、HYM8563 RTC 与 `rk3588-dvfs=6` 均已在真机闭环。当前下一阶段核心待克外设：**AP6275P Wi-Fi 固件下载与网卡驱动**（PCIe `14e4:449d` 链路已就绪）。

---

## 一、 历史踩坑卡点与防再犯红线（必读，严禁重犯）

### 卡点 1：裸跑 `unixnu build payload` 导致 ESP 载荷残缺
- **故障表现**：进系统后黑屏、无上滑手势条（缺 Home 键形态声明）、进程被 AMFI/TrustCache 强杀或 `/private/var` 挂载失败。
- **根本原因**：手动拼接 `./unixnu build payload` 极易漏传 `--owner-trust-cache`、`--data-ramdisk`、`--gpu-addon`、`--unique-chip-id`，或漏跑 `patch-fydetab-toml.py` 及漏检 ADT `buttons/home-button-type=2`。
- **防再犯红线**：**永远禁止裸调 `unixnu build payload`**。所有 ESP 镜像构建与发布必须且只能通过四重门禁脚本 [`UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh`](../UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh)（自动强校验 FAT32 五大非空载荷、`payload.json` 四项 SHA-256、ADT `fyde,fydetab-duo` + `thin-bezel` + `home-button-type=2`、全部引导项 `args < 1000` 字节）。

### 卡点 2：内核启动参数超过 1000 字节硬上限（`kernel_args >= 1000 bytes`）
- **故障表现**：打包报错拒绝生成，或菜单变体（如 `xnu-gui-log` 追加参数后）截断失效。
- **根本原因**：构建脚本重复向 `board.toml` 注入 `mali-*` 参数，未给 `patch-fydetab-toml.py` 预留余量。
- **防再犯红线**：[`UniXNU-fydetabduo/board.toml`](../UniXNU-fydetabduo/board.toml) 基础 `kernel_args` 总长必须控制在 **`< 880` 字节**（截至 `boot-23` 为 `875` 字节，变体最大 `924/999` 字节），[`build-plugin-and-esp.sh`](../UniXNU-fydetabduo/scripts/malimetal/build-plugin-and-esp.sh) 只允许更新 `trust_cache_sha256`，禁止自动往 `board.toml` 追加启动参数。新增默认开关时优先让驱动默认开启或清理冗余默认值（如移除与默认 `0` 重复的 `armcpu-mmio-sgi=0`）。

### 卡点 3：UEFI 卡死在 `UNIXNU 0.1.0 starting as firmware boot option`
- **故障表现**：在 FydeOS 下刷完 `esp` 重启后，停在 EDK II 启动项首行进不去菜单。
- **三重根因**：
  1. FydeOS（ChromiumOS）的 `cros-disks` 守护进程会自动挂载 `/dev/mmcblk1p2`，未卸载直接 `dd`/写裸盘会导致 Linux 页缓存脏块回写冲掉新 FAT32 BPB；
  2. UEFI 旧配置开启了 `RK_EMMC_ENABLE = TRUE`（`ConnectAll()` 扫描内置 eMMC 12 个分区且违反零变砖隔离原则）、`PcdDebugPropertyMask = 0x0f`（`ASSERT` 静默进 `CpuDeadLoop()` 死锁）以及 `UniXNUMemMapDxe` 3 秒定时器在引导期并发读写 FAT32；
  3. `vcc_3v3_sd_s0`（`GPIO4_B4`）未在 UEFI 早期平台初始化显式拉高。
- **防再犯红线**：
  - [`UniXNUFydetabDuo.dsc`](../uefi-fydetabduo/UniXNUFydetabDuo/UniXNUFydetabDuo.dsc) 永久锁定 `RK_EMMC_ENABLE = FALSE`、`ENABLE_MEMMAP_DIAG = FALSE`、`PcdDebugPropertyMask = 0x02`；
  - [`RockchipPlatformLib.c`](../uefi-fydetabduo/UniXNUFydetabDuo/Library/RockchipPlatformLib/RockchipPlatformLib.c) 保持 `GPIO4_B4` 早期输出高电平；
  - [`fydeos-lan-flash-sd.sh`](../UniXNU-fydetabduo/scripts/fydeos-lan-flash-sd.sh) 写盘前强制 `umount -lf` + `blockdev --flushbufs`，写盘后强制回读物理扇区验证 `FAT32` 与 `0x55AA` 签名；每次下发刷机命令前先用 `curl -fsSI http://127.0.0.1:18765/p2-esp.img` 确认主机 HTTP 服务在线。

### 卡点 4：解锁进主屏幕 `backboardd` 闪退弹回锁屏（iOS 512 KiB GCD 线程栈溢出）
- **故障表现**：锁屏上滑进桌面约 2.5 秒后黑屏转菊花回到锁屏（`mali: backboardd closes its connection`，固定死在 `vkpipe n=76`）。
- **根本原因**：为缩短 Rust 桥接库编译耗时，曾临时去掉 `lto = "fat"` 与 `codegen-units = 1`（静态库从 184 MB 膨胀至 296 MB）；而 iOS `libdispatch` GCD 工作线程默认栈仅 **512 KiB**，`metal2vulkan-runtime` 在调用方线程内联执行 AIR→SPIR-V 编译与 PanVK Bifrost 后端编译时直接撞穿栈保护页触发 `SIGSEGV`。
- **防再犯红线**：
  - [`build-bridge.sh`](../UniXNU-fydetabduo/scripts/malimetal/build-bridge.sh) **严禁移除 `lto = "fat"` 与 `codegen-units = 1`**；
  - 永久保留 [`0004-apple-8mb-compiler-thread-stack.patch`](../UniXNU-fydetabduo/patches/malimetal/0004-apple-8mb-compiler-thread-stack.patch)：所有运行时线程强制 8 MiB 栈，且 `on_compile_stack()` / `has_compile_stack()` 自动将任何 `< 4 MiB` 线程栈上的着色器解析、管线编译与反射卸载到 8 MiB 独立线程执行。

### 卡点 5：点击「设置 → 关于本机 → iPadOS 版本」UI 永久假死
- **故障表现**：点击 `iPadOS Version` 后主线程 100% CPU 卡死无法进入二级页。
- **根本原因**：Mesa PanVK 的 Bifrost/Valhall 寄存器分配器（`bi_register_allocate`）在编译 `metal2vulkan` 内部 64 位整数瓦片可达性计算核 `OwnedModule::TileReach`（`shaderInt64`）时陷入 2000 轮寄存器溢出死循环。
- **防再犯红线**：永久保留 [`0003-disable-tile-reach-capture-on-panvk.patch`](../UniXNU-fydetabduo/patches/malimetal/0003-disable-tile-reach-capture-on-panvk.patch)，在 `consumes()` 与 `capture_steps()` 默认禁用 GPU TileReach 捕获（除非显式设置 `M2V_ENABLE_TILE_REACH_CAPTURE=1`），统一走主机侧 viewport/scissor 瓦片范围计算。

### 卡点 6：只读 IOSurface / No-Copy 缓冲 CPU 脏缓存花屏 & USB 1 ms Babble & 外置盘弹出顺序
- **GPU 缓存一致性**：只读/写后不改的 `IOSurface` 与 `newBufferWithBytesNoCopy` 必须按 `IOSurfaceGetSeed` 门控执行 `DC CVAC` 刷缓存（[`0001-flush-readonly-iosurface-and-nocopy-buffers.patch`](../UniXNU-fydetabduo/patches/malimetal/0001-flush-readonly-iosurface-and-nocopy-buffers.patch) + [`0002-mali-flush-host-bo-dcache.patch`](../UniXNU-fydetabduo/patches/malimetal/0002-mali-flush-host-bo-dcache.patch)），否则 GPU DMA 读到旧物理内存会产生横条纹花屏。
- **Pogo 键盘底座 OHCI 调度**：必须先停掉并清零 EHCI `CONFIGFLAG=0`，再以 **8 ms 错峰周期链表** 轮询 `1c4f:007c`（1 ms 会触发 GL852G Hub EOF2 babble `st=0x301`）；触控板物理方向需逆时针旋转 90°（`dx = rawDy, dy = -rawDx`）。
- **外置工作盘弹出顺序**：`/Volumes/UnixnuWork` 是挂载在 `/Volumes/XW-Data/fydetab-unixnu/unixnu-work.sparsebundle` 上的稀疏镜像，且被 OrbStack `unixnu-build` 虚拟机自动共享挂载。下班弹出前必须按序执行：**停止 `:18765` HTTP 服务 → `orb stop unixnu-build` → 先弹出 `/Volumes/UnixnuWork` → 再弹出物理盘 `/Volumes/XW-Data`**。

### 卡点 7：`edk2-rk3588` `CruLib` signed-`k` 像素时钟偏移导致 Himax TDDI 触控超时（`boot-15` 已解决）
- **故障表现**：Himax `HX83121A` 主片卡死在 TCON slot `0x0a`，每 1.0 秒触发 `excp 0xec` 看门狗复位，`0x20017eb0 == 1` 进不了正常触控态。
- **根本原因**：上游 `edk2-rk3588` `CruLib` 将小数分频 `k = 0x8000` 当作无符号数，而硬件按有符号 `-0.5` 解释，把像素时钟从 `275.000 MHz` 拉偏至 `273 MHz`，导致双片级联 TDDI 同步失效。
- **防再犯红线**：永久保留 [`Vop2Dxe.c`](../uefi-fydetabduo/UniXNUFydetabDuo/Override/Vop2Dxe/Vop2Dxe.c) 的纯整数 `V0PLL = 1100.000 MHz / 4 = 275.000 MHz` 覆盖（不动 `AUPLL`，保持 `MODE_CON00=0x155`）、`LP2HS = 0x8dd26` 以及 `VIDEO_MODE` 后释放 `TP_RST` 的顺序。详见 [`TOUCHSCREEN_BRINGUP.md`](TOUCHSCREEN_BRINGUP.md)。

### 卡点 8：滑动关机（`RB_HALT`）触发 `vnode_rele_ext(-1)` Panic 及锁内断电卡死（`boot-18` 已解决）
- **故障表现**：滑动关机后在 `vfs_unmountall(FALSE)` 触发 `vnode_rele_ext(-1)` Panic 或停在黑屏背光常亮 30 秒以上不断电。
- **根本原因**：① 上游 XNU `set_rootvnode()` 未给 `kernproc->p_fd.fd_cdir` 单独加 `vnode_ref`，在 SystemCryptex union-mount 覆盖 `/` 时 `checkdirs()` 对 `disk5s1` 根 vnode 释放两次；② 关机/Panic 路径不能分配内存或走带锁驱动。
- **防再犯红线**：永久保留 [`fydetab-rootvnode-cdir-ref.patch`](../UniXNU-fydetabduo/patches/xnu/fydetab-rootvnode-cdir-ref.patch)、[`fydetab-halt-system-off.patch`](../UniXNU-fydetabduo/patches/xnu/fydetab-halt-system-off.patch)、[`fydetab-halt-watchdog.patch`](../UniXNU-fydetabduo/patches/xnu/fydetab-halt-watchdog.patch) 以及 [`FydetabPower.cpp`](../UniXNU-fydetabduo/package/FydetabPower/FydetabPower.cpp) 启动期预映射的 `PWM14`/`SPI2` 无锁 RK806 `DEV_OFF`（`0x72 |= BIT(0)`）路径。

### 卡点 9：`com.apple.fairplayd.A2` 退出循环死锁 `lockdownd` 导致改设备名卡 UI（`boot-21` 已解决）
- **故障表现**：打开「设置 → 通用 → 关于本机 → 名称」输入新名称点 `Done` 后 UI 永久卡死。
- **根本原因**：无 Apple SEP 环境下 `com.apple.fairplayd.A2` 反复以状态码 `0` 退出重启，阻塞依赖它的 `lockdownd`（`SetDeviceName`）与 FairPlay 客户端。
- **防再犯红线**：永久保留 [`fydetab-disable-fairplayd.patch`](../UniXNU-fydetabduo/patches/xnu/fydetab-disable-fairplayd.patch)（启动时无损拼接 `/private/var/db/com.apple.xpc.launchd/disabled.plist` 并写 `disabled.migrated`，保留 `fydetab-disable-fairplay=0` 逃生开关）；改动该补丁前后必跑宿主机 ASan/UBSan + `plutil` 回归测试 [`test-launchd-disabled.py`](../UniXNU-fydetabduo/tests/test-launchd-disabled.py)。

### 卡点 10：16:10 竖屏（800×1280 pt）Crescendo 软键盘右侧裁切（`boot-19` 已解决）
- **故障表现**：竖屏呼出系统软键盘时，`delete` / `done` / `shift` / 收起键盘按钮被裁出屏幕右边界。
- **根本原因**：`UIKitCore` 在 `1280 > 1210` 且 `!enableProKeyboard` 分支落入 12.9" 逻辑并启用 Crescendo `TUIKeyplaneView`，将键盘撑宽到 `834 pt`。
- **防再犯红线**：[`board.toml`](../UniXNU-fydetabduo/board.toml) 的 `text_fixups` 必须同时保留 4 条 iPadOS 17.7.11 基线修补（`profiles.py` 会整表替换而非追加）与 4 条 `UIKitCore` 键盘修补，切回经典 `UIKBKeyplaneView`（Wildcat-Portrait）。

### 卡点 11：音频 GPIO 供电轨雷区 & macOS APFS `decmpfs` 经 VirtioFS 读出全零头文件（`boot-22` 已解决）
- **致命 GPIO 雷区**：EVB10 参考代码的扬声器功放使能是 `GPIO4_A2`，但 **Fydetab Duo 的 `GPIO4_A2` 是整机主 `vcc_5v0` 供电使能脚**！误写会直接拉掉整机 5 V 轨。Fydetab Duo 必须锁定 `hp-con=GPIO4_A4`、`spk-con=GPIO4_A5`、`hp-det=GPIO1_C0`。
- **VirtioFS `decmpfs` 坑点**：macOS CommandLineTools 的 `CoreAudio.framework/Headers/*.h` 使用 APFS 透明压缩（`decmpfs`），在 OrbStack Linux VM 内直接读取会得到全 `\x00` 字节导致编译失败。
- **防再犯红线**：编译音频 HAL 插件必须通过 [`build-fydetabduo-audio-hal.py`](../UniXNU-fydetabduo/scripts/build-fydetabduo-audio-hal.py) 先在 macOS 宿主机拷贝头文件到工作区，再进 Linux 用 `clang-20` 编译并合入 `NativeMaliMetal.addon`；[`pack-fydetabduo-esp.sh`](../UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh) Gate 1b / Gate 4 会在启用 `evb10-audio-hal=1` 时强制校验 `audio/Evb10Audio.driver/Evb10Audio` 与 `Info.plist` 存在。

### 卡点 12：串口环形日志含 `\x00` 字节导致 `grep` 误判 Binary
- **现象与约定**：`FYDELOG2` 环形日志导出文件（`.cache/hw-logs/boot-*.log`）末尾或擦除区间含 `\x00`，直接 `grep` 会输出 `Binary file matches` 漏看关键日志。分析日志统一用 Python 去 `\x00` 或 `grep -a`。

---

## 二、 已闭环里程碑记录与当前待办方案

### 已闭环：Himax `HX83121A` 触控屏、关机、键盘、时区、音频与实体音量键（`boot-15` ~ `boot-23` ✅）
- **Himax `HX83121A` 触控屏**（原待办 1，✅ 已解决）：通过纯整数 `V0PLL=275.000 MHz` + `LP2HS=0x8dd26` + `VIDEO_MODE` 后释放 `TP_RST` 打通（`boot-15`），并在 `boot-18..23` 升级至 I2C4 400 kHz 快速模式（自动回退 100 kHz）+ `fydetab-touch` 优先级 92；完整过程保留在 [`TOUCHSCREEN_BRINGUP.md`](TOUCHSCREEN_BRINGUP.md)。
- **早期卡顿与「iPadOS Version」停顿**（原待办 2，✅ 已显著缓解）：移除 `xnu-gui-log` 冗余 `mali-plugin-stacks=Preferences`，合入 `rk3588-dvfs=6`（`rk3588-dvfs-boost-ms=600`、`rk3588-gpu-min=400`），并固定磁盘着色器缓存；首次冷编译仅几秒，后续命中缓存流畅进入。
- **0-Panic 滑动关机 / 竖屏键盘 / 北京时间 / `fairplayd.A2` / ES8323 音频 / SARADC 实体音量键**（✅ 已解决）：全部经 `boot-18` ~ `boot-23` 真机验证并合入 `main`（`0486762..c1a66ce`）。

---

### 当前待办 1：打通 `AP6275P`（`BCM43752A2`）PCIe Wi-Fi 固件下载与网卡驱动（最高优先级 P0）
- **当前已验证基线**：[`FydetabWifi.cpp`](../UniXNU-fydetabduo/package/FydetabWifi/FydetabWifi.cpp) 已在真机拉起 `pcie2x1l2`（segment 4）Gen1 x1 `L0` 链路，读出 PCI VID:PID `14e4:449d` 与 `chipid 0x1042aae8`。
- **下一步施工要点**：
  1. 准备 Fydetab Duo 原厂 `BCM43752A2` PCIe 固件（`fw_bcm43752a2_pcie_ag.bin`、`nvram_AP6275P.txt`、`clm_bcm43752a2_pcie_ag.blob`）放至本地 `.cache/firmware/`（严禁入 Git）；
  2. 实现 PCIe Backplane 窗口映射、ARM CR4/CA7 核复位与 RAM/NVRAM 下载、MsgBuf 共享内存环（H2D/D2H）握手；
  3. 对接 `IO80211` / `ifnet` 虚拟网卡与 `wifid`，真机验证扫描 SSID、WPA2/WPA3 关联、DHCP 与网络访问。

### 当前待办 2：蓝牙（`UART9`）、内置 `PDM1` 数字麦与辅助传感器（P1）
- **蓝牙**：`UART9_M2`（`GPIO3_D2..D5`）+ `BT_REG_ON_H`（`GPIO0_D4`）+ H4 固件加载（`/dev/cu.BLTH`）。
- **内置麦克风**：RK3588 `PDM1_M1`（`GPIO1_B2`/`B3`）接入 `FydetabAudio` 输入流（当前优先已完成 3.5 mm 耳机 + 扬声器输出闭环）。
- **辅助传感器**：`LIS2DW12` 加速度计（`I2C3 0x19`，自动旋屏）、霍尔磁吸合盖（`GPIO0_D3`）、指纹模组（`SPI3`）。

### 当前待办 3：eMMC 双持迁移（P2，需先冷备份）
- 在 Wi-Fi 等核心外设成熟后再考虑迁入内置 256 GiB eMMC；操作前必须先用外置 512 GiB 硬盘盒对 `/dev/mmcblk0` 完成全盘只读冷备份。
