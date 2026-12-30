# Fydetab Duo iPadOS 17.7.11 — 踩坑复盘红线与待克问题工程方案

> 更新日期：2026-12-30
> 截至 `boot-73`，真机已验证 UEFI → UniXNU → iPadOS 17.7.11 稳定启动，60 Hz VOP2 直扫 + Mali-G610 Metal 硬件加速（含 `0005`–`0010` 渲染优化）、Himax `HX83121A` 10 指触控（400 kHz / prio 92）、`LIS2DW12` 自动旋屏、霍尔磁吸合盖熄屏/唤醒、竖/横屏软键盘对齐、PWM14 背光与充电亮灭灯、北京时间默认时区、`Settings → Name` 正常修改、滑动关机零 panic 断电（RK806 `DEV_OFF`）、`ES8323` 扬声器/3.5 mm 耳机热插拔音频、RK3588 SARADC 实体音量键、Pogo 键盘/触控板/Home 键、SBS 电池、HYM8563 RTC、`rk3588-dvfs=6`、**`AP6275P` Wi-Fi 满格信号与双向联网**（`boot-47`/`boot-72`）。
>
> `boot-73` 验证了手机蓝牙配对、加密建链和 43 帧 H.264 硬件编码。内置 PDM1 已在 `boot-56` 和 `boot-64` 采到输入。`boot-78` 实机看到 Wi-Fi 图标正常、录屏约两分钟后出现在「照片」。`boot-79` 上 Safari 录到了声音，重启后还能找到录屏，但拖动进度条始终是同一画面。蓝牙音频和首次发现延迟需另测。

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

### 卡点 14：`AP6275P` 信号图标回退与 `WebKit.GPU` 沙盒拒绝

> **`boot-76` 回归**　实机反馈电池旁的 Wi-Fi 图标又只有一格。满格时 `boot-72` 第 1729 行为 −56 dBm，`boot-76` 第 1702、1769 行为 −55、−56 dBm。两轮的 5536 字节 `ioctl 386` 都成功了（各自第 1801、1899 行），未复现 `boot-69` 的错误 102。现有样本无法说明图标为何变成一格，也不能代表整个会话的信号变化。

**RSSI 通知**　21H461 的 `wifid` 订阅了 `APPLE80211_M_RSSI_CHANGED`（事件 39）。`IO80211` 的 `__dispatchlqmChangedEvent`（`0x1dfd82fd0`）要求至少 184 字节。旧驱动每 15 秒只更新自己的 RSSI 缓存，通用通知函数也只能复制 112 字节载荷。现在驱动在同一连接上取得有效读数后通知系统，跨重连的读数直接丢弃。内核事件头、接口名和载荷共 `24 + 16 + 184 = 224` 字节，低于本版内核的 288 字节上限。日志记录前四次通知，此后每 16 次记一条。`rc=0` 只证明内核接受了通知，界面格数以实测为准。

**`boot-78` 复测**　实机确认电池旁的图标显示正常。第 1732、1880、1989、2396、3515、4699 行的事件 39 采样在 −56 至 −52 dBm 之间，均返回 0。第 1881、1990、2397 行紧接着记录到 `ioctl 386` 成功。本轮关闭了蓝牙，无法单独确认哪项变化让图标恢复。

- **故障表现**：① Wi-Fi 已正常高速收发包，但状态栏与设置页信号图标始终只显示 1 格；② Safari 打开 WebGL/Canvas 页面时 `com.apple.WebKit.GPU` 触发 `panvk_priv_bo_create` `VK_ERROR_OUT_OF_HOST_MEMORY` 或 `getpagesize()=-1` 拒绝全部 `IOSurface`。
- **根本原因**：
  1. `boot-69.log` 实锤 `wifid` 查询 `ioctl 386`（`APPLE80211_IOC_LQM_SUMMARY`，5536 字节）返回 `102`（`EOPNOTSUPP`），当时链路质量摘要不可用。仅凭这一条无法解释之后的格数变化。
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

### 卡点 16　PDM1 上电瞬态、输入门控与 Safari 录音异常（`boot-52..79`）

- 早期系统提示音触发 `StartIO` 时也会启动 PDM1，CIC 滤波器上电后的前 0.36 秒内出现过 `rms_s16=2767` 的瞬态。[`FydetabPdm.h`](../UniXNU-fydetabduo/package/FydetabAudio/FydetabPdm.h) 和 [`Evb10Input.h`](../UniXNU-fydetabduo/hal/Evb10Input.h) 改为按 CoreAudio `ReadInput` 时间戳启动采集，100 ms 无读则停采并清环。默认弱信号增益为 16×，带软限幅、200 ms 静音和 20 ms 线性渐入。
- `boot-56` 采集 5,897,342 帧，人声比安静时高 14.6 dB，HAL 命中率 99.98%。`boot-64` 第 1 项采集 508,397 帧。第 2 项曾出现 Safari 波形平直、停止后报错。`boot-73` 第 6988 行的 `reads_seen=0` 属于此前的硬件停机报告。第 7453 行 Safari 才建立 GPU 连接，到第 8345 行发起关机前没有新的音频请求或 HAL 报告。WebKit 的 `msgid=2880` 匹配目标是 `IOPlatformExpertDevice`。这些证据不足以确定录音失败的环节。
- `boot-76` 第 2 项的 Safari GPU 连接期间，7 次 HAL 报告全零。`boot-78` 第 113 行确认 `bt=0 trace=1 venc=1`。实机先录屏，再单独测 MDN Web Dictaphone，页面无波形、保存失败，未测 WebRTC 音量计。第 5509 行停编，第 5672 行 PDM1 硬件已关闭，读取和启动次数均为零。第 5813–8505 行 Safari GPU 连接期间，10 次 HAL 统计全零，未见新的 `start in`。关闭蓝牙后仍可复现，录屏顺序、权限和录音页面的影响还需区分。详见[麦克风记录](PDM_MICROPHONE.md#boot-78-evidence)。
- [`boot-79` 录音成功](PDM_MICROPHONE.md#boot-79-evidence)。同样是第 9 项 VENC only，这次没有新录屏。WebRTC 的 Instant 和 Slow 都有变化，Web Dictaphone 录到了声音。第 7868 行累计启停各 3 次、3,393,558 帧，采集失败 0 次。第 9199 行 HAL 命中 3,386,817 帧，非零 3,262,037 帧。总计约 70.70 秒，不能分配给特定网页。是否先录屏、是否先打开音量计都发生了变化，触发条件未定。误启动 `boot-80` 没有对应测试活动，不纳入蓝牙对照。
- `FYDETAB_DIAG=mic` 使第 9 项显示 **iPadOS (Mic A/B)**。第 9 项的 **VENC only**（BT 0、VENC 1）和 **Both off**（0、0）只差 VENC，和第 2 项（2、1）只差蓝牙。第 9 项还有 **BT only**（2、0）。第 1 项同时改变跟踪和 EFI 内存设置。详见[同一 ESP 上的对照步骤](PDM_MICROPHONE.md#matched-controls-on-one-esp)。
- 诊断模式下，HAL 确认共享统计页后，空闲时约每 15 秒重报一次累计值，不保存音频样本。零值重复只说明该页计数未增长。缺失报告不能当作零，GPU 连接也不能代替录音请求。

### 卡点 17　AP6275P 手机配对与首次发现延迟（`UART9` + `BCM4362A2`，`boot-59..73`）
- **卡点 A（`GPIO0_D4` 上拉误判与复位时序，`boot-59/60/62`）**：冷上电时 `BT_EN`（`GPIO0_D4`）为外部上拉输入，读 `EXT_PORT` 会误报已占用，关口恢复输入方向又会重新上电。处理：以 UART9 冷态为准，高电平进场强制拉低 2 秒复位、RTSn 拉低 100 ms、恢复自动流控后等 1 秒，关口时保持 `GPIO0_D4` 驱动低电平；共享 `HYM8563 CLKOUT` 32.768 kHz 仅在关闭时启用（[`Hym8563Clkout.h`](../UniXNU-fydetabduo/package/FydetabPower/Hym8563Clkout.h)）。
- **卡点 B（`kern.hv_vmm_present=1` 锁死 `bluetoothd`，`boot-65 → boot-69`）**：ADT `/defaults/vmm-present=1` 虽是 AMFI/Sandbox/`watchdogd` 必需，但 21H461 `/usr/sbin/bluetoothd` 4 处调 `isVirtualMachine()` 读到 `1` 后直接落入 `CBStackControllerVMStack` 并把 `powerState` 锁死在 `3`，完全不拉 `BlueTool` 和 `UART.SK`。处理：新增 [`fydetab-bt-vmm-hide.patch`](../UniXNU-fydetabduo/patches/xnu/fydetab-bt-vmm-hide.patch) 在 `fydetab-bt=2` 时仅对 `bluetoothd` 返回 `0`（+0 B `boot-args`），并在 [`UartSkywalk.c`](../UniXNU-fydetabduo/package/FydetabBluetooth/UartSkywalk.c) 补 `fydetab_sk_resetting()` 消除断开重刷 PatchRAM 期间的抢跑竞态。
- **UART9 接收受限**时，[`Uart9Probe.h`](../UniXNU-fydetabduo/package/FydetabBluetooth/Uart9Probe.h) 原来用 `FCR=7`，接收 FIFO 每 1 字节触发一次。配合 Auto-RTS 和 `IOSleep(1)` 轮询，`boot-72` 观测到的接收速度约 500 B/s。改为 `FCR=0x87`（32 字节触发），配合收发短轮询 `16×25 µs` 和 [`H4Pump::drain()`](../UniXNU-fydetabduo/package/FydetabBluetooth/H4Pump.h) 有界排空，单轮最多 4096 B / 4 ms。
- **手机配对已验证**。`boot-73` 的 PatchRAM 下载由 4039 ms 缩短至 1391 ms，累计接收 508,948 B，`rx_dropped=0`、`lostSync=0`、`maxRx=305`。第 8403–8405 行记录 `links=1 auth=1 ssp=1 encrypted=1`。链路失败数为零，控制器命令仍有失败记录。蓝牙音频需要单独回放验证。
- **首次发现慢仍待定位**。第 2990–4848 行之间 BLE 广播计数增加 10,958，Classic Inquiry 计数保持 1，尚无结果。第 4994 行记录第二次 Inquiry 和首个 EIR。第 8404 行累计 14 次 Inquiry 命令、6 次 Inquiry Complete 事件和 24 个 EIR。旧日志缺少命令受理与取消计数，不能据此把延迟归因于 BLE 广播或 `0xfce9`、`0xfce2` 返回的 `0x1`。本轮只增加[诊断计数](BLUETOOTH_BRINGUP.md#discovery-and-audio-checks)，调度保持不变，待真机复测。

### 卡点 18　系统录屏约两分钟后出现在「照片」，回放转圈或画面不动（`boot-49..79`）
- **卡点 A（`NativeLegacyDisplay` slot 345 误当取消触发 Panic，`boot-49`）**：21H461 slot 345 是无副作用的 `TimingEnable` 查询，slot 346 才是队列清理；修复后恢复正常且不再二次 panic（[`test-swap-recovery.py`](../UniXNU-fydetabduo/tests/test-swap-recovery.py)）。
- **卡点 B（`QuartzCore` 缺 `AppleM2ScalerCSCDriver` 致 `backboardd` SIGABRT，`boot-65`）及横屏旋转跳过 GPU 克隆（`boot-69`）**：无硬件 IOSA 时 `create_new_iosa_manager()` 直接 `abort()`；不能全局改 `ChipID=0xfe00`（会破坏 BGRA 扫描与 ASTC）。处理：在 [`board.toml`](../UniXNU-fydetabduo/board.toml) 追加 4 条 `dyld_shared_cache_arm64.03` 4 字节 `text_fixups` 启用内置 `rgb_to_420f` Metal GPU 克隆并在旋转态保持启用，并在 [`NativeLegacyDisplay.cpp`](../UniXNU-fydetabduo/package/FydetabDisplay/NativeLegacyDisplay.cpp) 覆写 slot 206/207（`get/set_color_remap_mode`），`boot-69/72/73` 录屏全程 `backboardd` 零崩溃。
- **卡点 C（`AppleAVE2Driver` 拒绝 `mediaplaybackd` 致“资源写入器无法存储”，`boot-72 → boot-73`）**：21H461 `AVAssetWriter`/`VTCompressionSession` 运行在 `/usr/libexec/mediaplaybackd`（`LC_UUID 4C276E36-...`），原白名单漏放该进程。处理：[`FydetabAve2.cpp`](../UniXNU-fydetabduo/package/FydetabVenc/FydetabAve2.cpp) 白名单与 `NativeSandboxGrantProcess` 补齐 `mediaplaybackd` 与 `avconferenced`（单测 [`test-ave2-service.cpp`](../UniXNU-fydetabduo/package/FydetabVenc/tests/test-ave2-service.cpp) & [`test-screen-recording-fixups.py`](../UniXNU-fydetabduo/tests/test-screen-recording-fixups.py)）。
- `boot-73` 第 6687–6701 行记录 `mediaplaybackd`（PID 335）打开第二个 AVC 会话，前三帧分别耗时 4468、4462、4433 µs，平均约 4.45 ms。第 6941 行 `stopped frames=43` 确认编码器共返回 43 帧 1200×1920 H.264。用户没有看到保存报错，也没在「照片」中找到成片。日志未记录文件是否落盘、是否入库。
- **`boot-76` 实机仍看不到录屏**。第 4218 行硬编停止，共 40 帧。第 4251–4331 行「照片」与 `assetsd` 打开数据库相关文件。第 6520 行写入进程删除一个视频文件，第 6546–6548 行 `assetsd` 两次打开视频并成功重命名。探针无法确认这些操作指向同一文件。按第 4167、4222 行和第 6531、6576 行的 `tl sync` 单调时钟估算，停录与首次记录到的视频重命名相隔约 **125–129 秒**。入库提交与播放均未证实。
- 第 6588 行记录了 `mediaplaybackd` 首次打开 Mali 连接，第 6740 行内存占用仍为 38 MiB。第 6754–6756 行显示进程触及 25 MiB 限额后被 Jetsam 终止（`1/0x7`）。21H461 四份机型配置对该进程设置的闲置硬上限均为 25 MiB，活跃软上限为 2500 MiB。这次退出发生在重命名之后，无法解释此前两分钟的延迟。`boot-73` 中该进程在系统发起关机后正常退出。详见[录屏时序](SCREEN_RECORDING.md#boot-76-on-21h461)。
- **[`boot-78` 实机确认「照片」可见](SCREEN_RECORDING.md#boot-78-on-21h461)**。第 5509 行停编，共 66 帧。第 7608 行 `assetsd` 成功重命名视频，两者相隔 **123.687–127.830 秒**。实机约两分钟后能看到录屏，点开一直转圈。第 8590–8591 行 `mediaplaybackd` 正常退出，未见上次的 Jetsam 终止。探针不记录只读打开、解码或首帧显示，无法据此判定视频损坏或解码器故障。
- **「照片」的管线统计有误**。第 6844 行的 `failed=46700` 出现在视频改名之前。该值对应累计创建耗时 46.7 ms。旧插件给桥接层的 10 个计数只留了 8 个位置，还误把耗时当成失败次数。现按接口预留 10 个位置，从下标 4 读取失败次数。[主机测试](../UniXNU-fydetabduo/tests/test-photos-metal-stats.py)覆盖了容量和各字段映射。旧版把下标 4 记在 `msg info`，第 6685–6991 行中 8 次均为 0，且全部早于视频改名。「照片」创建 Metal 设备并启动统计线程后，只采样约 40 秒，不能据此判断之后的播放。
- **[`boot-79` 能拖动时间轴，画面不变](SCREEN_RECORDING.md#boot-79-playback-evidence)**。本次无新编码会话。第 8049 行「照片」打开 GPU 连接，第 8132–8746 行 8 次修正后的管线统计均为 `failed=0`。第 8364、8601、9074 行 `mediaplaybackd` 依次以 SIGKILL 退出，PID 为 340、393、405，均早于第 9292 行关机。三次 `2/0x9` 只说明信号 9，不能套用 `boot-76` 的 Jetsam 结论。Safari 视频可播放，日志无法分辨具体样片。
- **区分取帧和回放**。新版在每个成功写入的样本回调前读取源 IOSurface 的 16×16 亮度网格。相邻帧任一点变化计入 `y_changed`，至少 16 点绝对差达到 8 计入 `y_major`。停编只输出汇总，随后清空网格。网格可能漏掉局部变化，也无法证明 DMA 里的内容和成片一致。新增 `read-open` 只统计完成查找与授权后的只读视频打开，`playback-kill` 从内核构造的信号记录提取上下文 PID 和固定角色。二者都不能证明某帧已解码。
- [入库诊断](../UniXNU-fydetabduo/patches/xnu/fydetab-photo-import.patch)按进程角色、操作、文件类别和成败分别限量统计，记录 PID、操作和数字结果，不输出路径、文件名或媒体内容。`kind=movie` 帮助跟踪视频文件交接，`kind=db` 表示图库数据库相关文件操作。打开数据库不能证明事务已提交。未匹配到的文件名、已打开的描述符和超过配额的事件都可能没有记录。

### 卡点 19：双启动（iPadOS 17.7.11 + macOS 27.3）ESP 合并与 15 项菜单防退化红线
- 通过 [`pack-fydetabduo-esp.sh`](../UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh) 打包，由 [`merge-dualboot-esp.py`](../UniXNU-fydetabduo/scripts/merge-dualboot-esp.py) 合并。现有双启动卡通过 [`fydeos-lan-flash-sd.sh`](../UniXNU-fydetabduo/scripts/fydeos-lan-flash-sd.sh) 的 `esp` 模式更新。刷写器先核对 `/sys/block/mmcblk1/device/type == SD`，只写 microSD 第 2 分区，保留第 3 分区 iPadOS、第 4 分区 `FYDELOG2` 和第 5 分区 macOS。绝不触碰 `/dev/mmcblk0`，避开第 6 项 **Reset Data**。
- 双启动菜单保留 15 项。UniXNU 在基础参数和选中的 `confirm_args` 之间插入一个空格。每种组合都须小于 1000 字节。2026-12-30 的诊断包中，`board.toml` 默认参数为 878 字节，计入第 7 项 macOS 的确认选项后最长 991 字节。第 9 项麦克风菜单的三个组合各为 989 字节。

临时打包时显式指定 `PUBLISH_ESP_3B`、`PUBLISH_ESP_P2` 和 `PUBLISH_ESP_DUALBOOT`。旧脚本只指定前两项时，合并文件仍会写到在线目录。打包脚本现按上述顺序取第一个指定文件的父目录，其他未指定的输出也留在该目录。原有三个默认路径在无覆盖时保持不变。

### 2026-12-30 诊断版与复测版验收

用 `FYDETAB_DIAG=mic` 打包，iPadOS 内核为 `351f4dd6fb8f`，单系统 ESP 为 `b3ee588cde41`。合并时保留 macOS 内核 `4f74425a3b86`、其余 4 个载荷及原菜单。双启动镜像 SHA-256 前缀为 `51a293fcc1af`。后续任一系统重新发布都会改变整包哈希。

16 个 C++ 测试程序通过 ASan/UBSan，77 项 Python 测试通过，包含真实 21H461 共享缓存字节检查。Pass B 核验 18 个 IOStorageFamily 地址。四门禁通过后，在临时目录和局域网发布目录分别通过 HTTP 回读完整 256 MiB，逐字节比对两套系统的 10 个载荷。见上文 `boot-76` 的实测结果。

**Wi-Fi 复测版**　iPadOS 内核 `d4eaac4f86c0`、单系统 ESP `56c0e0cbfdae`、双启动 ESP `e42d7e0a3788`，macOS 菜单及其 5 个载荷逐字节保持原样。16 组 C++ ASan/UBSan 与 83 项 Python 测试、Pass B 的 18 个存储地址、四道打包门禁均通过。回环和局域网两次 HTTP 下载均核对了 256 MiB 整包、10 个载荷及菜单，最长参数 991 字节。设备端只改了 Wi-Fi 信号通知，未更改录屏和录音实现。`boot-78` 结果见卡点 14、16、18。

**「照片」统计复测版**　2026-12-30 16:37（UTC+8）完成局域网回读。iPadOS 内核仍为 `d4eaac4f86c0`，单系统 ESP 为 `ee7f41d16068`，双启动 ESP 为 `c6dca5692a37`。合并时保留当时的 macOS 菜单及 5 个载荷（内核 `59ff5ade38e3`）。插件包 6 个文件中仅 `NativeMaliMetal` 变化，同步更新四条目 owner 摘要。麦克风与录屏编码实现未改，实机回放和录音待测。

Linux 虚拟机内的插件构建曾因再次调用 `orb` 而失败。改为在虚拟机内直接调用交叉编译器，macOS 宿主机仍通过 `orb` 调用。两条路径重建的 `BlueTool`、`owner.bundle` 和 `board.addon` 逐字节相同。16 组 C++ ASan/UBSan 和 86 项 Python 测试通过。增量 Pass B 核验 18 个存储接口地址，四道打包门禁通过，回环和局域网均已通过 HTTP 回读 256 MiB 并比对 10 个载荷和 15 个菜单项。最长启动参数 991 字节。

**录屏画面诊断版（主机验收）**　针对 `boot-79`，iPadOS 内核 `381421dfef2d`、单系统 ESP `995c587871fb`、双启动 ESP `935776c42f59`。16 组 C++ ASan/UBSan、88 项 Python 测试、Pass B 的 18 个存储地址、四道打包门禁及 256 MiB 回环 HTTP 回读均通过。对比上一版双启动包，10 个载荷中仅 iPadOS 内核和设备树中的随机种子有变化，菜单与 macOS 载荷保持一致。主机验证不代表实机录屏播放已经恢复。

---

## 二、 已闭环里程碑记录与当前待办方案

### 已闭环里程碑（`boot-15` ~ `boot-73` ✅）
- **触控、关机、键盘、时区、音频、实体音量键（`boot-15..23` ✅）**：纯整数 `V0PLL=275.000 MHz` + Himax 400 kHz 触控、0-Panic RK806 滑动关机、竖/横屏软键盘对齐、`Asia/Shanghai` 默认时区、`fairplayd.A2` 禁用、ES8323 扬声器/耳机热插拔音频、SARADC 实体音量键。
- **`AP6275P` Wi-Fi、自动旋屏、合盖与背光（`boot-43..72` ✅）**：`BCM43752A2` PCIe 固件 104 ms 启动与高速收发、`ioctl 386` 查询成功（格数见卡点 14）、`LIS2DW12` 自动旋屏、霍尔合盖熄屏/唤醒、PWM14 防零亮度锁死与充电亮灭灯。
- **`boot-73`** 验证了手机配对和硬件编码。手机完成认证、SSP 和加密建链。RKVENC0 返回 43 帧 1200×1920 H.264。此次未确认「照片」可见性和蓝牙音频。

---

### 当前剩余待办（按优先级）
1. 更新带有亮度采样的 ESP，选 **9 · iPadOS (Mic A/B) → VENC only**，避开第 6 项。先在「照片」播放旧片并拖动时间轴，分别看计时和画面。再关掉录屏麦克风，录一段 10 秒的明显画面切换，保持亮屏三分钟后检查新片。按[录屏排查步骤](SCREEN_RECORDING.md#trace-the-import-on-the-next-hardware-boot)核对样本数、时长、画面变化和进程退出，最后回 FydeOS 用 `/log` 回传。
2. 麦克风问题若复现，在同版内核上先单独打开 Web Dictaphone，比较录屏前后结果。每次关页等 15 秒。详见[麦克风对照](PDM_MICROPHONE.md#boot-79-evidence)。
3. 排查**首次蓝牙发现慢**时，对照 Inquiry 的受理、取消和完成计数，再决定是否调整调度。另用音频配件验证输出设备选择与实际播放，评估 `BTAudioHALPlugin`。
4. **其余外设与 eMMC 迁移（P2）**：指纹模组（`SPI3`）；在完成 `/dev/mmcblk0` 全盘冷备份后规划 eMMC 迁移。
