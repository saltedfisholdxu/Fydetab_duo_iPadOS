# Fydetab Duo iPadOS 17.7.11 — 踩坑复盘红线与待克问题工程方案

> 更新日期：2026-12-23
> 当前真机状态（`boot-7` 验证通过）：UEFI → UniXNU → iPadOS 17.7.11 稳定启动，60 Hz VOP2 直扫 + Mali-G610 Metal 硬件加速正常，Pogo 键盘/触控板/Home 键/SBS 电池正常，**解锁进入主屏幕稳定不闪退**，**打开「设置 → 通用 → 关于本机 → iPadOS 版本」不再死锁（首次冷编译约 2~3 秒后正常进入二级页）**。当前唯一核心待克外设：**Himax `HX83121A` 12.35" In-Cell 触摸屏**。

---

## 一、 历史踩坑卡点与防再犯红线（必读，严禁重犯）

### 卡点 1：裸跑 `unixnu build payload` 导致 ESP 载荷残缺
- **故障表现**：进系统后黑屏、无上滑手势条（缺 Home 键形态声明）、进程被 AMFI/TrustCache 强杀或 `/private/var` 挂载失败。
- **根本原因**：手动拼接 `./unixnu build payload` 极易漏传 `--owner-trust-cache`、`--data-ramdisk`、`--gpu-addon`、`--unique-chip-id`，或漏跑 `patch-fydetab-toml.py` 及漏检 ADT `buttons/home-button-type=2`。
- **防再犯红线**：**永远禁止裸调 `unixnu build payload`**。所有 ESP 镜像构建与发布必须且只能通过四重门禁脚本 [`UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh`](../UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh)（自动强校验 FAT32 五大非空载荷、`payload.json` 四项 SHA-256、ADT `fyde,fydetab-duo` + `thin-bezel` + `home-button-type=2`、全部引导项 `args < 1000` 字节）。

### 卡点 2：内核启动参数超过 1000 字节硬上限（`kernel_args >= 1000 bytes`）
- **故障表现**：打包报错拒绝生成，或菜单变体（如 `xnu-gui-log` 追加参数后）截断失效。
- **根本原因**：构建脚本重复向 `board.toml` 注入 `mali-*` 参数，未给 `patch-fydetab-toml.py` 预留余量。
- **防再犯红线**：[`UniXNU-fydetabduo/board.toml`](../UniXNU-fydetabduo/board.toml) 基础 `kernel_args` 总长必须控制在 **`< 880` 字节**（当前 `817` 字节，变体最大 `866` 字节），[`build-plugin-and-esp.sh`](../UniXNU-fydetabduo/scripts/malimetal/build-plugin-and-esp.sh) 只允许更新 `trust_cache_sha256`，禁止自动往 `board.toml` 追加启动参数。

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

---

## 二、 明日待办问题与根治工程方案

### 待办 1：打通 Himax `HX83121A` 12.35" In-Cell 触摸屏（最高优先级 P0）

#### 1. 已锁定的硬件实证与反汇编结论
通过 FydeOS 真机只读寄存器快照与 XNU `boot-6` 1:1 对比，结合 `Himax_firmware.bin`（NDS32 V3m 大端指令集）反汇编，已排除 SoC 显示链路问题并精确定位根因：
- **已排除项**：RK3588 的 `CRU / VOP2 / DSC0 / VOP_GRF / DSI0 / DCPHY0` 寄存器、DDIC `0x300xx004` 寄存器、I2C4 100 kHz 通信以及片内 SPI Flash 固件版本（`fw=0x4104c20b cfg=0xa3f2bc cid=0xb5aa5`）与 FydeOS **100% 一致**。
- **精确差异点**：
  | 寄存器 | FydeOS（触控正常） | XNU（1.0s 看门狗复位 `excp 0xec`） | 固件反汇编含义 |
  | --- | --- | --- | --- |
  | `0x10007f40` | `0xd7468819`（bit30=1） | `0x97468819`（bit30=0） | 主从初始化完成标志位 |
  | `0x20017eb0` | `0x00000004` | `0x00000001` | `4` = Display-On 正常触控扫描态；`1` = Display-Off/LPWUG 态 |
  | `0x10007b74 / 78` | `0x07060610 / 0x70d` | `0x02000210 / 0x702` | `0x0d382` 按 `0xaaaa9999`（正常）vs `0x55556666` 配置的扫描参数 |
  | `0x20017f54 / dc4` | `0 / 0` | `1 / 1` | 休眠/异常降级标志 |
  | `0x80020e08 / 1224` | `12→10→0e→0c→0b→04→01` 循环 | **卡死在 slot `0x0a`，`dbg224=0x57`** | `0x0e184 → 0x0dc6e`：主片通过级联桥 `0xd000xxxx` 死循环等待从片在 slot `0x09` 写入握手字 `0x5555aaaa / 0xaaaa6666` 超时触发 1.0s WDT |
- **为什么 FydeOS 能握手成功**：FydeOS `dmesg` 显示其并非使用标准 `panel-simple`，而是运行定制驱动 **`panel-simple-dsi-fyde`** + **`himax_tp.ko`**（存在 `supplier:mipi-dsi:fde20000.dsi.0 -> i2c:4-0048` 时序绑定），在面板上电/唤醒时协同控制双芯片级联 TDDI 的 `LCD_RST_N`（`GPIO3_PC6`）、`TP_RST`（`GPIO1_PB4`）与 DSI `0x11/0x29` / AHB 唤醒寄存器。

#### 2. 明日三步实证施工方案（预计 40 分钟闭环，拒绝盲猜）
1. **Step 1 — 只读提取 FydeOS 定制模块节拍（5 分钟）**：
   在平板进入 FydeOS 后，只读打包回传 `/lib/modules/$(uname -r)/` 下的 `himax_tp.ko` 以及内核中 `panel-simple-dsi-fyde` 符号段到主机 `.cache/`（`.gitignore` 已屏蔽二进制，绝不入 Git）。
2. **Step 2 — 静态反汇编比对 `panel-simple-dsi-fyde` 与 `himax_tp.ko`（15 分钟）**：
   用 `llvm-objdump -d` 精确提取：
   - `panel-simple-dsi-fyde` 在 `prepare` / `enable` 阶段相比标准 `panel-simple` 多做了哪一步（例如 `LCD_RST_N` 与 `TP_RST` 同步脉冲、或额外的 MIPI DCS 级联使能命令）；
   - `himax_tp.ko` 在 `probe` / `drm_notifier_callback(UNBLANK)` 中写入的具体 AHB 寄存器序列（如 `0x10007fd0` `_ap_notify_fw_sus(0)`、`0x90000048`、或 Zero-Flash/Overlay 动作）。
3. **Step 3 — 1:1 移植并真机验收（20 分钟）**：
   将提取到的精确时序合入 [`CsotDsiPanel.c`](../uefi-fydetabduo/UniXNUFydetabDuo/Library/RockchipPlatformLib/CsotDsiPanel.c) 与 [`FydetabPower.cpp`](../UniXNU-fydetabduo/package/FydetabPower/FydetabPower.cpp)，真机验证 `0x20017eb0 == 4`、TCON slot 自由循环、零 `excp 0xec`，直接打通 [`NativeHidInput.cpp`](../UniXNU-fydetabduo/package/FydetabHid/NativeHidInput.cpp) 的 `native_touch_*` 10 指触控事件链。

---

### 待办 2：消除点击「iPadOS Version」首次进入时的 2~3 秒停顿（P1 体验优化）

#### 1. 停顿原因
- 本次合入 `0003` + `0004` 补丁变更了 `RUNTIME_ID`（`fa5ffc35ef655fbd78772cc4004b424a`），使旧着色器缓存自然失效；首次点进「iPadOS 版本」富文本二级页时，在 8 MiB 编译线程上冷编译该页新增的 ~20 条 AIR→SPIR-V→PanVK Bifrost 着色器管线耗时约 2~3 秒（编译产物随后已持久化写入 microSD Data 分区 `/var/mobile/Library/Caches/com.apple.Preferences/m2v`，同版本二次点击即命中缓存）。
- 同时，当前默认引导项 `xnu-gui-log` 挂载了调试参数 `mali-plugin-stacks=Preferences`，每次 `Preferences` 触发插件编译/调用都会额外采集栈信息。

#### 2. 优化落地方案
1. **移除 `Preferences` 栈采样调试开关**：在 [`patch-fydetab-toml.py`](../UniXNU-fydetabduo/scripts/patch-fydetab-toml.py) 中去掉 `xnu-gui-log` 的 `"mali-plugin-stacks": "Preferences"`（或日常默认切至纯净 `xnu` 条目），消除设置 App 的调试追踪开销；
2. **固定 `RUNTIME_ID` 复用持久化着色器缓存**：后续 Stage 3C 触控/音频/Wi-Fi 均在内核 C++ 驱动中开发，不再改动 `m2v` 源码，`Preferences` 与 `backboardd` 的磁盘着色器缓存将跨重启永久命中；
3. **补齐 RK3588 大核 A76 DVFS 提频（`RK8602/RK8603` @ `I2C0 0x42/0x43`）**：将 Cortex-A76 从引导安全频点提升至 2.2 GHz+，使任何新装/冷启动 App 的首次着色器编译耗时再缩短 40%~50%。
