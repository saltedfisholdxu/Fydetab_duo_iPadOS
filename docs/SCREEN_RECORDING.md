# iPadOS 17.7.11 screen recording and display recovery

## Real-hardware H.264 encoding (`boot-65` → `boot-73`)

1. **`QuartzCore` IOSA `abort()` fixed via GPU compute clone (`boot-65` → `boot-69` → `boot-72`)**:
   - RK3588S has no `AppleM2ScalerCSCDriver`; `CA::IOSAManager::create_new_iosa_manager()` aborted `backboardd` with `SIGABRT` on recording start (`boot-65`), and rotated/landscape cloning cleared `w22` to disable GPU cloning (`boot-69`).
   - Added 4 targeted `dyld_shared_cache_arm64.03` 4-byte `text_fixups` in [`board.toml`](../UniXNU-fydetabduo/board.toml) (enabling QuartzCore's native `rgb_to_420f` Metal compute clone path without altering global `ChipID`) plus `NativeLegacyDisplay` slots `206`/`207` (`get/set_color_remap_mode`). Zero `backboardd` crashes across `boot-69/72/73`.
2. **`AppleAVE2Driver` `mediaplaybackd` allowlist (`boot-72` → `boot-73`)**:
   - `boot-72` failed saving with *"Asset Writer failed to save"* because 21H461 runs `AVAssetWriter`/`VTCompressionSession` in `/usr/libexec/mediaplaybackd` (`LC_UUID 4C276E36-FF87-3A11-AF4B-ABFAE6B2B948`), which was rejected 16× by `codecHost()`.
   - Added `mediaplaybackd` and `avconferenced` (`E7F3A2F2-...`) to [`FydetabAve2.cpp`](../UniXNU-fydetabduo/package/FydetabVenc/FydetabAve2.cpp) (`codecHost()` + `NativeSandboxGrantProcess`).
3. **`boot-73` verified hardware evidence**:
   - The second AVC session on PID 335 encoded **43 frames at 1200×1920**. The first three took 4468, 4462 and 4433 µs. The encoder stopped cleanly at line 6941. There was no reported save error. These counters describe samples delivered to the video client. That boot did not confirm persistence or visibility in Photos.
   - Photos opened a GPU connection at line 7047. Shutdown began at 8345, before the exits of `mediaplaybackd` and `replayd` at 8364 and 8368. The old filter did not cover the library services.

## Boot 76 on 21H461

The tester could not find the clip in Photos. The log shows a long gap between the last encoded frame and the first recorded movie rename by the library service.

| Local boot-76.log lines | Observation |
| --- | --- |
| 4006, 4015, 4218–4221 | The writer opened a movie, the second AVC session stopped after 40 frames, and the writer opened a movie again. |
| 4251–4331 | Photos and `assetsd` opened database files successfully. |
| 6520, 6546–6548 | The writer unlinked a movie. Then `assetsd` opened movies twice and renamed a movie. All four calls returned 0. The probe records file classes only. These events could involve different files. |
| 6588–6616, 6740, 6754–6756 | After the rename, `mediaplaybackd` opened its first logged Mali connection. Its reported footprint went from 3 to 61 MiB and was 38 MiB at the last sample. Jetsam killed it at the 25 MiB limit, before the shutdown announcement at 6768. |

The `tl sync` uptime samples bracket the stop at 243.600–245.692 seconds (4167, 4222) and the rename at 370.914–373.003 seconds (6531, 6576). This puts the gap at roughly **125–129 seconds**. The cause of the delay, database commit, and final playback remain unverified.

The 21H461 J120, J121, J207 and J208 Jetsam profiles all set a 25 MiB inactive hard limit and a 2500 MiB active soft limit for `mediaplaybackd`. Exit reason `1/0x7` means Jetsam's per-process memory limit. This later kill could affect post-processing. It cannot explain the earlier delay. On boot 73 the writer exited normally after shutdown started.

## Boot 78 on 21H461

**Device report, 2026-12-30.** The recording appeared in Photos after about two minutes. Opening it left a spinner on screen. The tester recorded the screen before trying Web Dictaphone in Safari. The WebRTC meter was untested. The time of the playback attempt relative to the Safari test is unknown.

| Local boot-78.log lines | Observation with Bluetooth off and VENC on |
| --- | --- |
| 5179–5183, 5214–5218, 5230–5233 | `mediaplaybackd` opened a movie for writing. The second AVC session produced 1200×1920 samples. The first was an IDR frame. |
| 5509–5511, 5538 | The encoder stopped after 66 frames. Stop and Close returned success. The writer opened a movie again. |
| 5813, 6529–6531, 7494–7495 | Safari opened a GPU connection. Photos later opened database files. The GPU connection cannot date the recording attempt in Safari. |
| 7556, 7582–7583, 7608, 7677–7681 | The writer unlinked a movie. `assetsd` opened movies twice, renamed a movie and opened movies five more times. All these operations returned 0. |
| 8496, 8590–8591, 8599 | Photos and the writer exited with signal and code 0 near shutdown. The log shows no repeat of the writer's boot 76 Jetsam termination. |

The `tl sync` samples at lines 5443 and 5512 bracket the encoder stop. Lines 7555 and 7615 bracket the first observed `assetsd` movie rename. The gap was **123.687–127.830 seconds**, close to the boot 76 interval. The probe cannot tie the unlink, opens and rename to one file. The clip's appearance confirms visibility in Photos. The cause of the delay, the saved bitstream and the first decoded frame remain unverified.

The Photos-specific `vkpipe` report at line 6844 predates the rename. Its `failed=46700` field contains total pipeline creation time in microseconds. The boot 78 logger read slot 1 as failures and provided eight words for ten bridge counters. The [plug-in build script](../UniXNU-fydetabduo/scripts/malimetal/build-plugin-and-esp.sh) now reserves ten words and reads failures from slot 4. A [host test](../UniXNU-fydetabduo/tests/test-photos-metal-stats.py) checks the generated report. This corrects the telemetry for future builds. The cause of the spinner remains open.

In that old format, `msg info` printed slot 4. It was zero in all eight samples (lines 6685–6991), all before the rename. After Photos creates its Metal device, the worker samples every fifth iteration of a 40-iteration loop with a one-second sleep. It gives no pipeline result for later playback. Boot 79 used the corrected counter layout.

## Boot 79 playback evidence

The existing recording was still visible after reboot. Play and Pause responded, but scrubbing showed the same image throughout. Safari video playback worked according to the tester. The logs do not identify which web samples played or whether the Photos timer advanced. There was no new AVE2 recording. Both the WebRTC meter and Web Dictaphone worked on [this boot](PDM_MICROPHONE.md#boot-79-evidence). The short Bluetooth-on boot 80 had no matching test activity.

| Local boot-79.log lines | Observation |
| --- | --- |
| 113, 303, 6469, 7706–7710, 8049 | Bluetooth was off, tracing and VENC were on. AVE2 was ready. PID 340 of `mediaplaybackd` opened a GPU connection before Photos did. |
| 8132–8746 | All eight corrected Photos GPU reports showed `failed=0`. The last reported eight pipeline creations totaling 31 ms. This measures pipeline creation only. |
| 8364, 8601, 9074 | PIDs 340, 393 and 405 of `mediaplaybackd` each exited with SIGKILL and `reason=2/0x9`. The third exit followed the final Photos counter report. |
| 9078, 9292, 9332 | PID 443 started before shutdown and exited with signal and code 0 during shutdown. |

On this XNU build, namespace 2 is `OS_REASON_SIGNAL`. Boot 76 recorded a different reason, `1/0x7` (Jetsam per-process limit). The three signals predate shutdown. Boot 79 cannot identify their senders or tie them to specific controls or files. The 66 AVE2 writes in boot 78 do not establish the saved track's sample count, timing, image changes or decoder output.

## Trace the import on the next hardware boot

Use the diagnostic ESP with the activity counters. Select **9 · iPadOS (Mic A/B) → VENC only** and avoid **6 · Reset Data**. One boot and one `/log` suffice.

1. Play the existing clip in Photos first. Note the elapsed timer, picture movement and whether seeking changes the image. If using a local track inspector, check the same clip afterwards. Report video sample count, duration, longest sample and whether widely separated frames differ. A picker may transcode the selected file. Keep the clip private.
2. With the recording microphone off, record **one** 10-second test. Alternate between two clearly different, non-sensitive screens several times without rotating. Stop and leave the display on for three minutes. Note whether the new clip appears and moves. No microphone retest is required.
3. Compare the new session's `stopped` counters with the new clip only. If large changes reach the input but playback looks static, check the saved track timing and decode it independently. If the sampled grid stays unchanged across large transitions, inspect the display clone and source synchronization first.

The [AVE2 driver](../UniXNU-fydetabduo/package/FydetabVenc/FydetabAve2.cpp) samples a 16×16 grid of luma on the held input surface after each successful sample write and before the callback. The first sample sets a baseline. `y_changed` counts adjacent pairs with any grid difference. `y_major` requires at least 16 of 256 points to differ by 8 or more levels. The grid can miss small changes and does not observe the actual DMA copy. `idr` sums the encoder's IDR flags and `bytes` sums MPP packet sizes before container processing. Only totals are logged. The session clears its grid on stop.

The filtered exit trace checks system-created SIGKILL reason records for `mediaplaybackd`. A complete record can produce `playback-kill` with a target PID, sender PID and fixed role label. Unknown names map to `other`. The sender reflects the context recorded when XNU constructed the reason. It need not be the service that decided to terminate playback. Missing or malformed fields suppress this extra line.

The [photo diagnostic](../UniXNU-fydetabduo/patches/xnu/fydetab-photo-import.patch) runs only with filtered exit tracing. It labels `replayd` as `replay`, `mediaplaybackd` as `writer`, `assetsd` as `assets`, `photolibraryd` as `library` and `MobileSlideShow` as `viewer`. It logs process start/exit and selected write opens, read-only movie opens, renames, links, clones and unlinks. Only roles, PIDs, operation, file class and numeric results appear. Each role/operation/class has separate limits of eight successes and eight failures.

- Look for `kind=movie` (.mov, .mp4, .m4v), then a library handoff or error. A temporary file can be deleted after a successful transfer.
- `kind=db` covers Photos.sqlite and its WAL and SHM companions. An open does not establish a transaction commit. Record visibility and playback separately.
- The original `open` counter covers write, create or truncate flags. The separate `read-open` counter covers read-only movie opens after vnode lookup and authorization. Early lookup failures on read-only opens are invisible. Neither event establishes a read, decoder selection or presentation.
- Missing rows are inconclusive. Files with other names, already open descriptors, other processes and events after a quota fills can be missed. On a failed lookup, a bounded user-path sample can race a rename. Treat that classification as a hint. The probes do not alter access decisions or stored data.

## Boot 49 on 21H461

Two attempts were reported on 2026-12-28. The saved log covers both within one boot. The first left a black spinner and a lock screen. Only the second has a captured kernel panic. The old kernel UUID is `705674D1-B23A-3726-842F-6EE6A75E665F`. Times below are display driver uptime.

| Time | Local boot-49.log lines | Observation |
| --- | --- | --- |
| +540 to +560 s | 6620, 6659–6677, 6755–6798, 6854, 6905 | The original backboardd and SpringBoard closed their Mali connections. Backboardd PID 525 was replaced by 540. Accepted, copied and retired counts advanced together from 2210 to 2522. |
| Around +600 s | 7729–7738, 7749–7750 | Backboardd closed its connection before the next audio input start request. PID 609 connected. The driver had opened 26 clients with a diagnostic table of eight. |
| +600 to +605 s | 7750, 7811–7813 | Accepted frames advanced from 2812 to 2813. Copies stayed at 2812 and retirements at 2811. No validation rejects, fence give-ups or latches above 50 ms were recorded. |
| After the stall | 7830–7831, 7874 | IOMFB waited five seconds for CommandWake. CPU 1 panicked in the slot 345 guard while servicing backboardd PID 609. |

## Why the second attempt stopped the kernel

1. The original wait code called slot 345 during timeout handling. The port still treated this call as unimplemented and deliberately panicked.
2. The ARM64 call returns to `0xfffffff00578c1cc`, the exact caller recorded in the panic. The original method reads the boolean for `TimingEnable`. Two other calls in the no-client path also branch on bit zero. Clearing the queue on this query would affect normal display transitions.
3. The separate slot 346 performs cancellation. The original timeout and exhausted-retry paths dispatch there. The panic prevented normal timeout recovery.
4. A copied frame can stall retirement if the original pending head disappears while VOP2 latches. The old completion path left the transfer busy on this failure, blocking the next validated head. The counters fit this sequence. The old log cannot establish which queue link changed.
5. Client replacement exposed a second lifetime issue. After the first eight clients the port stopped handling display power requests for later connections. That can affect waking after a restart. Its role in this particular stall is unproven.

The first backboardd exit remains unexplained. The log contains six input start requests and only zero RX reports. It cannot establish that the PDM receiver ran or that the microphone caused the failure.

## Recovery and verification

[NativeLegacyDisplay](../UniXNU-fydetabduo/package/FydetabDisplay/NativeLegacyDisplay.cpp) reports firmware timing ownership without side effects. On queue cancellation it drops stale work, keeps the scanout mappings pinned and delegates to the original queue cleanup. A stale completion cannot retire a successor even if its request address has been recycled. The [probe](../UniXNU-fydetabduo/package/LegacyDisplayProbe.cpp) continues handling lock and wake for known client classes after statistics fill up.

The [ABI checks](../UniXNU-fydetabduo/scripts/build-native-legacy-display.py) validate the original instruction sequences and 358 compiled slots. In the new kernel the timing query at `0xfffffff007b255a4` returns zero. The cleanup loads the original vtable at `0xfffffff005f38560` and calls offset 2784 (16 + 346 × 8), resolving to `0xfffffff00578a428`. The six remaining unclassified backend calls retain their guards.

The host ran 35 Python tests and seven C++ suites, including ASan and UBSan coverage for [queue recovery and 26 client opens](../UniXNU-fydetabduo/tests/test-swap-recovery.py), the [exit filter](../UniXNU-fydetabduo/tests/test-capture-exit.py) and audio input. The two-pass build and four ESP gates passed. All ten payload files extracted from the HTTP image matched their respective inputs byte for byte. A simulated ESP-only write and readback passed.

| Host artifact on 2026-12-28 | SHA-256 |
| --- | --- |
| iPadOS kernel | `f6076950e6c622ae2920351c7733afedaeda8b6f33c3e35c03ba03b5df504fde` |
| iPadOS ESP | `ea587c3bbae100d14690dd589c5acdd5710b0b862fa43ce136e27aafac837ec0` |
| Dual ESP with macOS kernel e40e42795054 | `a4bcdae5e963141748b185d05d23343f3281a063c86e9e4106fe5b3874b5e4b0` |

## Boot 64 and the 21H461 encoder

On 2026-12-29 the tester reported no working recording. The 878-byte launchd
argument line (537 after removing NULs) matches `xnu`, the basic entry.
The lack of `fydetab-pdm=1` leaves the filtered exit logger inactive even
though PDM1 input works by default. Backboardd closed its Mali connections
at lines 4562 and 4652, with a SpringBoard close at 4576. These events
alone do not identify a fatal signal. Boot 57 explicitly logged two
backboardd SIGABRT exits. Boot 64 contains no kernel panic.

The 21H461 recorder requests H.264. The AVC software registration routine
at unslid address `0x201125d40` returns immediately. Before this change
the display kernel had no AVE2 user client. That left the system hardware
encoder path unavailable. An earlier failure in screen cloning or composition
could still abort backboardd before the encoder receives a frame.

### Encoder build

Use `UniXNU-rk3588-common` revision `10df4ce8b58a` with the normal display
build. The [board builder](../UniXNU-fydetabduo/scripts/build-fydetabduo-venc.py)
checks the four common source files it consumes. The common MPP builder
verifies revision `9b56348cc61393c84662e6d6dd78feae67773a36` against
`scripts/data/Rk3588Venc/core/mpp.lock`. It accepts a local source tree
in `$MPP` or the project cache under `.cache/mpp/<revision>`. Keep fetched
sources out of Git. The live build excludes upstream demo trace recordings,
synthetic fallback frames, user-memory dumps and stack painting.

- `xnu-gui-log` enables `fydetab-venc=1 outside-bs=0 outside-splash-tail=0`.
  The [platform driver](../UniXNU-fydetabduo/package/FydetabVenc/VencPlatform.cpp)
  checks that the final EFI map and the board reservation table both cover
  the entire 48 MiB window at `0x6a000000`. If the loader lacks this feature
  expect `DMA window unverified, disabled`. A firmware update is outside an
  ESP-only test.
- Only RKVENC0 at `0xfdbd0000` is used. The driver checks power, bus, clocks,
  device ID `0x50603312`, both MMUs, reset state and the MPP register ranges.
  A submission timeout or overflow stops new submissions for this boot.
  The live build has a single encoder session. No second core is needed.
- The [AVE2 client](../UniXNU-fydetabduo/package/FydetabVenc/FydetabAve2.cpp)
  targets the 21H461 media hosts. Its IOSurface creator entry at
  `0xfffffff004baaa24` is checked in the prelinked kernel and at runtime.
  The request ring must belong to the caller. Output surfaces have the
  same owner. No additional sandbox grant is requested.
- Prepare uses the unique pending record of kind `0x4568`. Start carries
  its sequence at descriptor offset `0x94`. Stop, Complete, YUV and
  ResetMultipass use offset `0x14`. An invalid, stale or duplicated request
  is rejected. H.264 and HEVC packets are checked before writing the
  21H461 sample descriptors. Inputs must be NV12 (`420v` or `420f`) with
  even dimensions up to 2560 per side and 4,096,000 pixels. A size change
  requires restarting the stream. Test one orientation first.
- The AVE2 Open reply contains two words. Start returns a queue depth of
  four. Other successful selectors that request a status get one zero word.
  The H.264 level accounts for padded macroblocks per frame and per second.
  At 1080 × 1920 it is 4.0 at 30 fps and 4.2 at 60 fps. At 1600 × 2560 it is
  5.0 at 30 fps and 5.1 at 60 fps. These are stream parameters. Actual
  capture frame rates on the tablet are unknown.

### Hardware test

For the [boot 79 playback follow-up](#trace-the-import-on-the-next-hardware-boot), use entry 9. The following is the broader Bluetooth-on baseline.

1. For the combined baseline select **2 · iPadOS (GUI + Log)**. The early log should read
   `fydetab: profile bt=2 trace=1 venc=1`. This confirms the selected
   arguments only. Entry 1 is labeled **iPadOS (BT Off)** and leaves
   the experimental encoder off. For a Bluetooth-off comparison
   use #9 → VENC only and verify that BT is off with VENC on.
2. Disconnect headsets and run the [audio-only test](PDM_MICROPHONE.md)
   first. Close the recording tab, wait for the microphone indicator to
   disappear and allow another 15 seconds for a HAL snapshot.
3. Check a screenshot in Photos. With the recording microphone off, record
   10 seconds of scrolling on a non-sensitive screen. Stop, wait three minutes
   and look for a playable clip in Recents and Screen Recordings. On a restart,
   stop and collect the log. On #2 only, time [Bluetooth discovery](BLUETOOTH_BRINGUP.md)
   after checking the clip.
4. Upload one boot with `/log`, or two consecutive boots with `/logs` after
   the [matched mic comparison](PDM_MICROPHONE.md#matched-controls-on-one-esp).
   Report the last successful action. Keep raw recordings private.

| Last evidence in the same boot | What to check |
| --- | --- |
| `profile` absent | Check the image and launchd flags before interpreting missing traces. |
| `EFI DMA verified` without `AVE2 ready` | Inspect clock, bus, ID, MMU and reset messages. |
| `AVE2 ready` without `open session` | Check VideoToolbox selection and the first display-client exit. |
| `selector=4 status=0` | The plug-in obtained its output buffers. Check selector 7 and the first frame. |
| `frame=` and `stopped frames=` | The encoder produced samples. Check file creation and playback on the device. |
| `capture-exit` and `capture-stack` | Match the PID, signal and shared-cache slide. Symbolize the failing thread with the matching 21H461 cache. Earlier builds used `evb10: crash`. |

The [exit trace](../UniXNU-fydetabduo/patches/xnu/fydetab-capture-exit.patch)
records the trap site before walking at most 20 user frames. The `up=`
lines contain up to six addresses each. Check the final `depth` and
`stop` fields for a short or interrupted walk. A different task, missing
registers or an unavailable shared cache are reported explicitly. Keep
raw traces local. The [log analyzer](../UniXNU-fydetabduo/scripts/analyze-peripheral-log.py)
prints selected events and frame counts without addresses or descriptions.

Host validation used 15 C++ test programs under ASan/UBSan and 48 Python
tests. The service test uses pre-encoded samples and a stub device. Simulated
MPP jobs verify memory use and register generation. Throughput, actual
bitstreams, screen capture and playback still need device evidence.

The subsequent host run added one [platform lifecycle test](../UniXNU-fydetabduo/tests/test-venc-build.py)
for 49 Python tests in total. Run it with the common source checkout in
`refs/UniXNU-rk3588-common` using
`python3 -B -m unittest -v UniXNU-fydetabduo/tests/test-venc-build.py`.
Its 26 isolated processes exercise DMA ownership, startup failures,
register bounds, consecutive jobs, timeout and failure handling with
simulated MMIO. This test does not require a kernel rebuild.

| Artifact delivered 2026-12-29 12:33 Asia/Shanghai | SHA-256 |
| --- | --- |
| iPadOS kernel | `84b5ebdc30b866304b0d9d23302da60c0761ccc79820a386cee63b34de563745` |
| iPadOS ESP | `74b3d19759b29393e08ef1ffa395dfe7a604332b66bc9e27c3a5248ac05ee7c6` |
| Combined ESP with macOS kernel e8fafbd1ae4f | `7fd807c12687b7f0341cc352830bf6061be311fd55499bd42d97e16a3bc9fbe1` |

### 2026-12-29 follow-up build

The second build includes the revised AVE2 replies, H.264 levels,
filtered crash traces and [Bluetooth power sequence](BLUETOOTH_BRINGUP.md).
All four packaging gates passed. A full 256 MiB LAN download matched the
local image. The five iPadOS files matched the standalone payload. The
five macOS files, macOS menu entries and order of all 15 entries matched
the pre-merge release. Entry 2 is the default and uses 989 argument bytes.
The final host run passed 15 C++ test programs and 63 Python tests,
including the local HCD transfer and the 21H461 shared-cache check.
The log analyzer also replayed 42 iPadOS and 18 macOS records. The last
device log at release was boot 64, which predates this kernel.

| Artifact delivered 2026-12-29 13:45 Asia/Shanghai | SHA-256 |
| --- | --- |
| iPadOS kernel | `0324bbd5516873d32ea4c5be73e0db682f829c5704573563a7534ca19bf0b9a1` |
| iPadOS ESP | `a75c7fba05969025ce844362144945c912717aad0e7847fca83ea41c49aa2c0f` |
| Combined ESP with macOS kernel f66853bbf7ac | `d6f3c1aba58e15e66142ab3f5c0614bd54fecc64c734fdda8144c9ad6ad47d80` |

The same `test-venc-build.py` command now exercises the local, hash-checked
MPP sources when present in the project cache or supplied via `MPP`. It
skips the MPP case if the cache is absent and `MPP` is unset. It does not
download source. The [integration test](../UniXNU-fydetabduo/package/FydetabVenc/tests/VencMppHost.cpp)
passes 1,280 jobs through MPP and the board submission routine across
eight sizes, two frame rates and two codecs. It checks the generated
H.264 sequence headers and the AVE2 writer. Register I/O and slice bodies
are simulated. File creation, playback and throughput remain unverified.

The board tests use ASan and UBSan. The locked MPP C sources use ASan
in this test because UBSan flags the null-based member offset in
`mpp_list.h` at `mpp_cfg_io.c:352`. A separate host run using compiler
offsets in temporary list and KMPP headers passed the same 1,280 jobs
with the common package's sanitizer flags. The shipped build uses the
original locked headers.
