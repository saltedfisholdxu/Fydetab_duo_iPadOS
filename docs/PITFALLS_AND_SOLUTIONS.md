# Fydetab Duo iPadOS 17.7.11 — 踩坑复盘红线与待克问题工程方案

> 更新日期：2026-12-30
> 当前真机状态（`boot-73` 验证通过）：UEFI → UniXNU → iPadOS 17.7.11 稳定启动，60 Hz VOP2 直扫 + Mali-G610 Metal 硬件加速（含 `0005`–`0010` 渲染优化）、Himax `HX83121A` 10 指触控（400 kHz / prio 92）、`LIS2DW12` 自动旋屏、霍尔磁吸合盖熄屏/唤醒、竖/横屏软键盘对齐、PWM14 背光与充电亮灭灯、北京时间默认时区、`Settings → Name` 正常修改、滑动关机零 panic 断电（RK806 `DEV_OFF`）、`ES8323` 扬声器/3.5 mm 耳机热插拔音频、RK3588 SARADC 实体音量键、Pogo 键盘/触控板/Home 键、SBS 电池、HYM8563 RTC、`rk3588-dvfs=6`、**`AP6275P` Wi-Fi 满格信号与双向联网**（`boot-47`/`boot-72`）、**`AP6275P` 蓝牙手机配对加密建链**（`boot-73`：`links=1 auth=1 ssp=1 encrypted=1`）、**`RKVENC0` 系统录屏硬件 H.264 编码与无报错保存**（`boot-73`：43 帧 `1200×1920` @ 4.4 ms/帧）均已在真机打通；内置 `PDM1` 麦克风在 Entry 1（`boot-56`/`boot-64`）已实机验收，当前遗留三项收尾：Entry 2 下 Safari 麦克风路由回归、录屏文件在「照片」App 中的入库可见性、以及高密度 BLE 环境下蓝牙首次发现速度优化。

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

### 卡点 13：进入图形界面后背光持续熄灭与充电灯色弱辨识（`boot-59/60 → boot-62` 已解决）

- **故障表现**：第 2 项两次启动都在显示上电后收到 `512 → 0` 的亮度请求，随后锁死在 `duty=0/600 blank=1`（触控和 VOP2 翻页正常但黑屏）；旧版充电指示灯仅靠红/绿区分，色弱用户难以辨别满电。
- **根本原因**：旧驱动把 `0` 亮度锁存为独立熄屏标志（`gUserDimmedOff`），唤醒和开盖均无法清除。
- **处理与防再犯红线**：[`FydetabPower.cpp`](../UniXNU-fydetabduo/package/FydetabPower/FydetabPower.cpp) 将亮度下限设为 `1`（范围 `1..1024`），收到 `0` 时保留上次有效亮度与进行中的渐变（`target=0 keep=512 duty=321/600 blank=0`），真正休眠、合盖和关机由独立电源事件熄屏；充电 LED 改为充电亮灯、满电或拔电灭灯。主机回放验证见 [`test-backlight-power.py`](../UniXNU-fydetabduo/tests/test-backlight-power.py)，`boot-62` 实机 539 次翻帧零 panic 验收通过。

### 卡点 14：`AP6275P` Wi-Fi 图标永久 1 格与 `WebKit.GPU` 沙盒拒绝（`boot-47/69 → boot-72` 已解决）
- **故障表现**：① Wi-Fi 已正常高速收发包，但状态栏与设置页信号图标始终只显示 1 格；② Safari 打开 WebGL/Canvas 页面时 `com.apple.WebKit.GPU` 触发 `panvk_priv_bo_create` `VK_ERROR_OUT_OF_HOST_MEMORY` 或 `getpagesize()=-1` 拒绝全部 `IOSurface`。
- **根本原因**：
  1. `boot-69.log` 实锤 `wifid` 查询 `ioctl 386`（`APPLE80211_IOC_LQM_SUMMARY`，5536 字节）返回 `102`（`EOPNOTSUPP`），iOS 拿不到链路质量摘要就退回 1 格；
  2. `com.apple.WebKit.GPU` 沙盒的 per-task MIG kobject 过滤表拦截了 `IOConnectMapMemory64/Unmap`（MIG `2863/2864/2819/2853`）、自任务 `mach_vm_*` 与只读 `CTL_HW/{HW_PAGESIZE,HW_MEMSIZE}`。
- **处理与防再犯红线**：
  1. 反汇编 21H461 `IO80211.framework` 还原 5536 B 结构布局，新增 [`WifiLqm.h`](../UniXNU-fydetabduo/package/FydetabWifi/WifiLqm.h) 并在 [`WifiNet.cpp`](../UniXNU-fydetabduo/package/FydetabWifi/WifiNet.cpp) 实现 `ioctl 386/57/18`（单测 [`test-wifi-lqm.cpp`](../UniXNU-fydetabduo/package/FydetabWifi/tests/test-wifi-lqm.cpp)），`boot-72` 实机信号格恢复满格；
  2. 永久保留 [`fydetab-gpu-webkit-sandbox.patch`](../UniXNU-fydetabduo/patches/xnu/fydetab-gpu-webkit-sandbox.patch)（严格限定在 `NativeSandboxGrantProcess` 服务、自任务 `curtask` 与两个只读 `CTL_HW` sysctl）。

### 卡点 15：横屏软键盘宽度裁切 & `LIS2DW12` 无陀螺仪自动旋屏（`boot-43/47` 已解决）
- **故障表现**：竖屏软键盘对齐后横屏仍出现居中缩进或边缘裁切；`LIS2DW12` 上报加速度后系统不自动旋转。
- **根本原因**：① 21H461 `-[UIKeyboardLayoutStar stretchKeyboardToFitKeyplane:]` 拿键盘树宽度（`768`/`1024`）对比 `screenTraits.keyboardWidth`（`800`/`1280`）触发异常拉伸；② `CoreMotion` 对 J120 默认等待 AOP SPU + 陀螺仪（`AppleSPUHIDDevice 0x20:0x8a`）。
- **处理与防再犯红线**：
  - 在 [`board.toml`](../UniXNU-fydetabduo/board.toml) 利用被禁用 Crescendo 方法后的空闲区写入 4 条 16B `text_fixups` + 分支跳板放行 `768→800` 与 `1024→1280` 原生尺寸（单测 [`test-keyboard-layout.py`](../UniXNU-fydetabduo/tests/test-keyboard-layout.py)）；
  - 追加 2 条 `dyld_shared_cache_arm64.05` `CoreMotion` `text_fixups` 清除 AOP SPU 位并置 `fFormFactor=0`，走原生 10 Hz 纯加速度计 `CLOrientationDetector`（配 [`FydetabAccelMath.h`](../UniXNU-fydetabduo/package/FydetabPower/FydetabAccelMath.h) 与霍尔合盖 `GPIO0_D3`），`boot-47` 实机全验收。

### 卡点 16：`PDM1` 内置数字麦克风上电瞬态爆音、输入门控与 Entry 2 路由回归（`boot-52..73`）
- **故障表现**：① 早期 `StartIO` 随系统提示音误启动 PDM1，且 CIC 滤波器上电前 0.36 s 出现 `rms_s16=2767` 瞬态；② `boot-56`/`boot-64`（Entry 1）WebRTC 与 Safari `Web dictaphone` 正常录音后，在开启蓝牙与编码器的 Entry 2（`boot-65/69/72/73`）下 Safari 波形变直线、`reads_seen=0`、停止后提示录音错误。
- **根因与已落地处理**：
  - [`FydetabPdm.h`](../UniXNU-fydetabduo/package/FydetabAudio/FydetabPdm.h) + [`Evb10Input.h`](../UniXNU-fydetabduo/hal/Evb10Input.h) 改为按真实 CoreAudio `ReadInput` 时间戳门控（100 ms 无读自动停采并清环），默认 ×16 弱信号软限幅增益 + 200 ms 静音 + 20 ms 线性渐入（`boot-56` 122.9 s 采满 `5,897,342` 帧、人声 +14.6 dB、99.98% 命中；`boot-64` 508,397 帧验证通过）；
  - `boot-73` 零 boot-arg 探针已排除 PDM1 硬件、`Evb10Audio` 初始化、`WebKit` 3 次 `msgid=2880`（实为 `IOProviderClass,IOPlatformExpertDevice`）以及 `mediaserverd`/`audiomxd`/`tccd`/`mediaplaybackd`/`replayd` 任何 `kobj deny` 或崩溃；问题已被锁定在 Entry 2 打开 `fydetab-bt=2` / `fydetab-venc=1` 后的 `WebKit.GPU` ↔ `MediaExperience` `PlayAndRecord` 会话层，下一步用 Entry 1 vs Entry 2 双启对照即可一锤定音。

### 卡点 17：`AP6275P` 蓝牙（`UART9` + `BCM4362A2`）四连卡点与首次手机配对闭环（`boot-59..73` ✅）
- **卡点 A（`GPIO0_D4` 上拉误判与复位时序，`boot-59/60/62`）**：冷上电时 `BT_EN`（`GPIO0_D4`）为外部上拉输入，读 `EXT_PORT` 会误报已占用，关口恢复输入方向又会重新上电。处理：以 UART9 冷态为准，高电平进场强制拉低 2 秒复位、RTSn 拉低 100 ms、恢复自动流控后等 1 秒，关口时保持 `GPIO0_D4` 驱动低电平；共享 `HYM8563 CLKOUT` 32.768 kHz 仅在关闭时启用（[`Hym8563Clkout.h`](../UniXNU-fydetabduo/package/FydetabPower/Hym8563Clkout.h)）。
- **卡点 B（`kern.hv_vmm_present=1` 锁死 `bluetoothd`，`boot-65 → boot-69`）**：ADT `/defaults/vmm-present=1` 虽是 AMFI/Sandbox/`watchdogd` 必需，但 21H461 `/usr/sbin/bluetoothd` 4 处调 `isVirtualMachine()` 读到 `1` 后直接落入 `CBStackControllerVMStack` 并把 `powerState` 锁死在 `3`，完全不拉 `BlueTool` 和 `UART.SK`。处理：新增 [`fydetab-bt-vmm-hide.patch`](../UniXNU-fydetabduo/patches/xnu/fydetab-bt-vmm-hide.patch) 在 `fydetab-bt=2` 时仅对 `bluetoothd` 返回 `0`（+0 B `boot-args`），并在 [`UartSkywalk.c`](../UniXNU-fydetabduo/package/FydetabBluetooth/UartSkywalk.c) 补 `fydetab_sk_resetting()` 消除断开重刷 PatchRAM 期间的抢跑竞态。
- **卡点 C（`UART9 FCR=7` + Auto-RTS 导致 300× 限流，`boot-72 → boot-73`）**：[`Uart9Probe.h`](../UniXNU-fydetabduo/package/FydetabBluetooth/Uart9Probe.h) 原写 `FCR=7`（`RT=00` = **1 字节 RX FIFO 触发阈值**），配合 `MCR=0x22` Auto-RTS 每收 1 字节就拉高 `RTSn` 流控，叠加 `IOSleep(1)` 把 1.5 Mbaud 限速 300× 到 `~500 B/s`（PatchRAM 耗 `4,039 ms`，单个 255 B EIR 需 ~500 ms，近处手机被芯片队列丢弃）。处理：改为 Linux `8250_dw` 标准的 `FCR=0x87`（32 字节触发）+ 收发短旋 `16×25 µs` + [`H4Pump.h`](../UniXNU-fydetabduo/package/FydetabBluetooth/H4Pump.h) 有界突发排空 `H4Pump::drain()`（单轮最多 4096 B / 4 ms，`4×25 µs` 续包，满环背压零空转）。
- **真机验收（`boot-73`）**：PatchRAM 下载由 `4,039 ms` 降至 **`1,391 ms`**，累计接收 **`508,948 B`**（`rx_dropped=0`, `lostSync=0`, `maxRx=305`），**首次真机完成 OP12 手机蓝牙发现、配对、认证、SSP 与加密建链（`links=1 auth=1 ssp=1 encrypted=1 failures=0`）**。注：办公环境高密度 BLE 广播（前 2 分钟 `10,958` 包）叠加 Broadcom 私有 VSC `0xfce9`/`0xfce2` 返回 `0x1` 导致首轮 Classic Inquiry 偏慢，触发第 2 轮 Inquiry 后迅速扫出并配对，后续继续优化扫描调度与蓝牙音频（`BTAudioHALPlugin`）。

### 卡点 18：iPadOS 17.7.11 系统录屏四连踩坑与 `RKVENC0` 硬件编码闭环（`boot-49..73` ✅）
- **卡点 A（`NativeLegacyDisplay` slot 345 误当取消触发 Panic，`boot-49`）**：21H461 slot 345 是无副作用的 `TimingEnable` 查询，slot 346 才是队列清理；修复后恢复正常且不再二次 panic（[`test-swap-recovery.py`](../UniXNU-fydetabduo/tests/test-swap-recovery.py)）。
- **卡点 B（`QuartzCore` 缺 `AppleM2ScalerCSCDriver` 致 `backboardd` SIGABRT，`boot-65`）及横屏旋转跳过 GPU 克隆（`boot-69`）**：无硬件 IOSA 时 `create_new_iosa_manager()` 直接 `abort()`；不能全局改 `ChipID=0xfe00`（会破坏 BGRA 扫描与 ASTC）。处理：在 [`board.toml`](../UniXNU-fydetabduo/board.toml) 追加 4 条 `dyld_shared_cache_arm64.03` 4 字节 `text_fixups` 启用内置 `rgb_to_420f` Metal GPU 克隆并在旋转态保持启用，并在 [`NativeLegacyDisplay.cpp`](../UniXNU-fydetabduo/package/FydetabDisplay/NativeLegacyDisplay.cpp) 覆写 slot 206/207（`get/set_color_remap_mode`），`boot-69/72/73` 录屏全程 `backboardd` 零崩溃。
- **卡点 C（`AppleAVE2Driver` 拒绝 `mediaplaybackd` 致“资源写入器无法存储”，`boot-72 → boot-73`）**：21H461 `AVAssetWriter`/`VTCompressionSession` 运行在 `/usr/libexec/mediaplaybackd`（`LC_UUID 4C276E36-...`），原白名单漏放该进程。处理：[`FydetabAve2.cpp`](../UniXNU-fydetabduo/package/FydetabVenc/FydetabAve2.cpp) 白名单与 `NativeSandboxGrantProcess` 补齐 `mediaplaybackd` 与 `avconferenced`（单测 [`test-ave2-service.cpp`](../UniXNU-fydetabduo/package/FydetabVenc/tests/test-ave2-service.cpp) & [`test-screen-recording-fixups.py`](../UniXNU-fydetabduo/tests/test-screen-recording-fixups.py)）。
- **真机验收（`boot-73`）**：`mediaplaybackd pid=335` 正常打开 `AppleAVE2Driver`（`open session=2 codec=AVC`），**RKVENC0 硬件编码 43 帧 `1200×1920` H.264（4.4 ms/帧，`idr=1 70452 B`，`stopped frames=43`）且无报错保存完成**。剩余收尾：排查录屏文件未出现在「照片」App 的入库链路（`replayd` → `assetsd`/`photolibraryd`）。

### 卡点 19：双启动（iPadOS 17.7.11 + macOS 27.3）ESP 合并与 15 项菜单防退化红线
- **约束**：统一通过 [`pack-fydetabduo-esp.sh`](../UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh) + [`merge-dualboot-esp.py`](../UniXNU-fydetabduo/scripts/merge-dualboot-esp.py) + [`fydeos-lan-flash-sd.sh`](../UniXNU-fydetabduo/scripts/fydeos-lan-flash-sd.sh) 只刷 microSD Part 2 ESP，强制校验 `type == SD`、绝不触碰 `/dev/mmcblk0`、自动保留 iPadOS Part 3 / `FYDELOG2` Part 4 / macOS 27.3 Part 5 与 15 项菜单顺序（`max_args = 989/999 B`），严禁用户误选第 6 项 `macOS 27.3 (Reset Data)`。

---

## 二、 已闭环里程碑记录与当前待办方案

### 已闭环里程碑（`boot-15` ~ `boot-73` ✅）
- **触控、关机、键盘、时区、音频、实体音量键（`boot-15..23` ✅）**：纯整数 `V0PLL=275.000 MHz` + Himax 400 kHz 触控、0-Panic RK806 滑动关机、竖/横屏软键盘对齐、`Asia/Shanghai` 默认时区、`fairplayd.A2` 禁用、ES8323 扬声器/耳机热插拔音频、SARADC 实体音量键。
- **`AP6275P` Wi-Fi、自动旋屏、合盖与背光（`boot-43..72` ✅）**：`BCM43752A2` PCIe 固件 104 ms 启动与高速收发、`ioctl 386` 满格信号显示、`LIS2DW12` 自动旋屏、霍尔合盖熄屏/唤醒、PWM14 防零亮度锁死与充电亮灭灯。
- **`AP6275P` 蓝牙配对与 `RKVENC0` 系统录屏硬件编码（`boot-73` ✅）**：`UART9 FCR=0x87` + `H4Pump::drain()` + `fydetab-bt-vmm-hide.patch` 真机打通手机蓝牙配对加密（`links=1 auth=1 ssp=1 encrypted=1`）；`QuartzCore` 4 条 GPU 克隆补丁 + `AppleAVE2Driver` `mediaplaybackd` 白名单真机打通 43 帧 `1200×1920` H.264 硬件编码（4.4 ms/帧）与无报错保存。

---

### 当前剩余待办（按优先级）
1. **Safari 麦克风 Entry 2 路由回归（P0）**：Entry 1（`boot-56`/`boot-64`）PDM1 录音正常，Entry 2（`boot-65/69/72/73`）Safari 未调 `audiomxd` `StartIO`；已排除硬件与 `kobj deny`，下一步用 Entry 1 vs Entry 2 双启日志对照隔离 `fydetab-bt=2`（`/usr/sbin` union / `BTAudioHALPlugin` stub）与 `fydetab-venc=1`。
2. **录屏在「照片」App 入库可见性（P1）**：`boot-73` 硬件编码与无报错保存已通，下一步排查 `replayd` 输出文件交接给 `assetsd`/`photolibraryd` 的落盘与索引链路。
3. **蓝牙发现速度与蓝牙音频路由（P1）**：分析高密度 BLE 广播及 Broadcom VSC `0xfce9`/`0xfce2` 拒绝时 Classic Inquiry 延迟，并按需放开 `BTAudioHALPlugin` 验证蓝牙耳机音频输出。
4. **其余外设与 eMMC 迁移（P2）**：指纹模组（`SPI3`）；在完成 `/dev/mmcblk0` 全盘冷备份后规划 eMMC 迁移。
