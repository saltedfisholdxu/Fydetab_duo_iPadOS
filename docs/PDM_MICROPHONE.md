# Fydetab Duo built-in microphone test

**Acoustic response verified on hardware (`boot-56`).** With `fydetab-pdm=1 fydetab-mic-gain=16`, Safari's live WebRTC meter (`Instant` and `Slow`) responded directly to speech. `boot-56.log` recorded a quiet floor of `rms_s16=18/18/17` (`-65.7 dBFS`, boosted `281..293` / `-41.3 dBFS`, `limited=0`) rising to `95/96/94` (`-50.8 dBFS`, boosted `1513` / `-26.7 dBFS`, `+14.6 dB` above quiet) during speech, with `5,896,270 / 5,897,428` HAL ring hits (99.98%), zero failures/overruns/underruns, and a clean `rk806 dev_off` shutdown.

PDM1 capture (`gain=16x` with soft limiter) is now enabled **by default** in `FydetabAudio` (overridable via `fydetab-pdm=0` or `fydetab-mic-gain=1`), with a 200 ms mute + 20 ms linear fade-in (`kDefaultSettleMuteFrames=9600`, `kDefaultSettleRampFrames=960`) to suppress the initial CIC power-on transient (`rms_s16=2767` in `boot-56` line 2921).

## Record and play back in Safari

**Safari capture worked on [boot 79](#boot-79-evidence).** Use the following sequence to check for a regression. Start a fresh **9 · iPadOS (Mic A/B) → VENC only** session. Avoid **6 · Reset Data**. Disconnect headsets, set a moderate speaker volume and close any restored microphone tabs. Leave Photos closed and skip screen recording. This separates live input from the recorder and the delayed Photos import.

1. Open the [WebRTC audio meter](https://webrtc.github.io/samples/src/content/getusermedia/volume/) first. Tap **Start** and allow microphone access. Watch **Instant** in quiet, then gently rustle a tissue near the tablet for 10 seconds. Note the response, microphone indicator and any error. Tap **Stop** if available, close the tab and **wait 15 seconds** for a HAL report.
2. Open [MDN Web Dictaphone](https://mdn.github.io/dom-examples/media/web-dictaphone/) in a new tab. The page requests the microphone on load. Note the permission prompt, indicator and waveform. Allow microphone access only. Close either page if it asks for camera access or an upload.
3. Tap **Record** and note whether **Stop** becomes available. If it does, speak a short, non-sensitive phrase for 5–10 seconds, then tap **Stop**. If prompted, accept the default clip name. Note whether a player appears. Try **▶** and check the timer and sound separately. Record any error text.
4. **Close the tab** and check that the microphone indicator goes away. **Stop** and **Delete** leave the microphone track open in the reviewed script. **Wait another 15 seconds**. Only then, optionally try the [existing recording in Photos](SCREEN_RECORDING.md). Return the boot log and observations only.

The [deployed script](https://mdn.github.io/dom-examples/media/web-dictaphone/scripts/app.js) reviewed on 2026-12-29 (SHA-256 prefix `7e5bea956d12`) requests `audio: true`, lets `MediaRecorder` select the encoding and plays a temporary Blob URL with the recorder's own MIME type. This follows [WebKit's local preview example](https://webkit.org/blog/11353/mediarecorder-api/). The reviewed code has no audio upload or persistent save step. Loading the page contacts GitHub Pages over HTTPS, and its code can change. For an offline trial disconnect networking after loading, keep the tab open without refreshing, then close it before reconnecting. Avoid private speech throughout.

The meter checks live input without creating a clip. A response establishes capture on that site only. A steady `0.00` can also reflect display rounding. Compare the HAL counters across the two tests. The microphone track can start before **Record**, so a clean clip cannot rule out a transient during the initial 200 ms of capture.

## Safari recording with Bluetooth on and off

### Boot 79 evidence

On 2026-12-30 the tester reported that both **Instant** and **Slow** moved on the WebRTC meter and that Web Dictaphone recorded sound. The [existing screen recording in Photos](SCREEN_RECORDING.md) still showed one image while scrubbing.

- In `boot-79.log`, L369 and L556 show the same 16× gain, PDM tracing, Bluetooth off and VENC on as boot 78. AVE2 was ready at L303. No encoder session opened in this log. Safari opened a GPU connection at L3092. An early audio session ended at L4761 with zero receiver reads.
- L6046–6345 show two PDM1 sessions totaling 650,628 frames. L6463–7870 show a third with 2,742,930 frames. The receiver stopped after **3,393,558 frames** (70.70 s at 48 kHz) with three starts, three stops, zero failures, no overruns or underruns and `active=0`. Photos opened its first logged GPU connection later at L8049.
- The HAL totals at L7768 remained unchanged through L9199. Of 3,391,960 requested frames, 3,386,817 hit the ring (99.85%) and 3,262,037 were nonzero. The misses were `before=3091 after=772 invalid=1280`. These device-wide totals cannot assign sessions to tabs or measure clip duration. The mix peak rose from 8,748 to 13,031 (L6786, L6910), but the source of that audio is unknown.

The short `boot-80.log` matches the reported accidental startup. L567 shows Bluetooth and VENC enabled. The log ends at L1093 without a Safari GPU connection, HAL totals or a capture session. Exclude it from Bluetooth comparisons.

VENC can be enabled during successful capture. Boot 78 included a prior screen recording and skipped the meter, so the change in outcome does not isolate either factor. If the failure recurs, try Web Dictaphone first on a fresh boot, before opening the meter. Compare with the same page on the same build after a short screen recording with its microphone off. Keep Bluetooth off and note any microphone permission prompt and the delay after stopping the recording.

### Boot 78 evidence

The tester recorded the screen first, then tried only Web Dictaphone in Safari. There was no waveform or usable clip. The WebRTC meter was **untested**. The Wi-Fi indicator looked normal. A recording appeared in Photos after about two minutes but playback kept spinning.

- L351 and L556 confirm 16× gain, PDM tracing, Bluetooth off and VENC on. L5189 and L5198 show output starting and input arming during recording. The [HAL](../UniXNU-fydetabduo/hal/Evb10AudioPlugIn.c) arms input on the first `StartIO` call, even for playback. The [receiver](../UniXNU-fydetabduo/package/FydetabAudio/FydetabPdm.h) requires a recent `ReadInput` request.
- Encoding stopped at L5509 after 66 frames. Audio stopped at L5545–5546. At L5672 the hardware was off with zero reads, starts, frames and failures. No later input start appears.
- Safari opened its GPU connection at L5813, after encoding stopped and before the first observed `assetsd` movie rename at L7608. The connection closed at L8505. These markers cannot date a tap or establish which tab was active.
- All 47 device-wide HAL reports were zero, including ten inside that GPU interval and the final report at L8635. Even `invalid` stayed zero. There is no evidence of a counted input frame or a PDM1 start. The log cannot show the site's permission decision or identify where the request stopped.

Web Dictaphone failed with Bluetooth off. Both `boot-76` and `boot-78` had VENC enabled and a screen recording before the Safari GPU marker. The kernels differ. Neither boot isolates the effect of prior recording.

### Earlier Safari evidence

On `boot-64`, the plug-in reported 507,334 hits and 484,944 nonzero frames (line 4417). On `boot-73`, PDM1 stopped with zero reads at line 6988. Safari opened a GPU connection later at line 7453. From there to shutdown at line 8345 there was no new audio request or HAL report. The two groups of WebKit matching failures refer to `IOPlatformExpertDevice`. This does not identify why the page failed to record. A playback session can also arm input without requesting samples.

### Boot 76 evidence

On the combined profile, hardware encoding stopped at L4218 before Safari opened its GPU connection at L4609. The last pre-Safari receiver report at L4256 had zero reads. Between L4609 and L6750, seven device-wide HAL reports (L4923–6521) had zero counts in all five fields. No new start request appeared in that interval. In contrast, the matching GPU interval on `boot-64` included two active PDM reports. A GPU connection is a timing marker only. These logs cannot establish whether a page requested or received microphone permission.

The encoder returned 40 frames. The first observed `assetsd` movie rename (L6548) followed the stop by roughly 125–130 seconds. At L6754–6756, `mediaplaybackd` crossed a 25 MiB watermark consistent with its inactive limit and exited under Jetsam. The observations cannot identify the renamed movie or prove a Photos import. Wi-Fi showed one bar despite a successful 5536-byte query (L1899), with the same driver as the full-bar run on `boot-72`.

### Matched controls on one ESP

Package with `FYDETAB_DIAG=mic` to put **iPadOS (Mic A/B)** at #9. The full menu still has 15 entries. Enter the submenu, wait half a second and move down from Cancel. Keep the same page, microphone permission, headset state, test duration and surroundings across boots. Run the microphone test **before** any screen recording or Bluetooth pairing.

| Selection | BT | VENC | Purpose |
| --- | --- | --- | --- |
| #1 BT Off | 0 | 0 | Normal startup without extra tracing |
| #2 GUI + Log | 2 | 1 | Reproduce the combined case |
| #9 → Both off | 0 | 0 | Check the effects of the other GUI + Log settings |
| #9 → BT only | 2 | 0 | Compare with #2 at fixed BT |
| #9 → VENC only | 0 | 1 | Compare with #2 at fixed VENC |

All three #9 choices keep the GUI + Log timeline, PDM trace, default 16× gain and EFI memory restrictions. Relative to #2, **VENC only** disables Bluetooth alone. Repeat the same microphone sequence on #2 of the same kernel before drawing conclusions about Bluetooth. To isolate VENC at fixed Bluetooth off, compare **VENC only** with **Both off**. Check each log's kernel profile before comparing results.

With explicit `fydetab-pdm=1`, the existing 5 s reporter repeats unchanged totals after three ticks once the HAL acknowledges the statistics page. An unchanged zero proves only that the counters on that page have not advanced. It cannot prove that the audio service is still running or that Safari asked for input. The analyzer retains the latest HAL snapshot before a Safari GPU connection and the final one. The diagnostics collect no samples.

## Boot 64 evidence

Line numbers refer to `.cache/hw-logs/boot-64.log` after removing NUL bytes. The tester observed input. The log confirms capture and delivery to the HAL.

- L312 shows 16× gain and a 9,600-frame mute followed by a 960-frame ramp. L4252–4257 and L4333–4338 show two active intervals with rising HAL hits and nonzero output. The final interval ends at L4382–4383 with `dropped=0`.
- L4380–4381 show 508,397 receiver frames (10.59 s at 48 kHz), one start and one stop, `active=0`, zero failures, zero overruns and zero underruns. L4417 shows 507,334 hits out of 508,492 HAL frame requests (99.77%), including 484,944 nonzero hits. The 1,030 early and 128 invalid requests were already counted at L4257.
- L4415 and L4831 show `mix peak 0`. L4834–4835 show a later output session with zero new receiver frames. These counters do not establish audible clip playback or voice quality. In a playback trial, look for a nonzero mix peak and confirm by ear that the test phrase is recognizable.

Run `python3 -B UniXNU-fydetabduo/scripts/analyze-peripheral-log.py .cache/hw-logs/latest.log`
to compare the last mixer peak, PDM1 stop and HAL counts. The peak can
include any system sound. The script retains final hardware-off and HAL
reports that arrive during shutdown, as in boot 56, while excluding
shutdown-related display and daemon exits.

## Boot 56 evidence

Local `.cache/hw-logs/boot-56.log` (518,026 bytes) confirms `fydetab-pdm=1 fydetab-mic-gain=16` at line 534 and 122.9 s of continuous capture (`5,897,342` frames, `starts=1`, `stops=1`, `failures=0`, `active=0`, `dropped=0`).

- **Startup transient (`t+155s`, L2921)**: first 17,475 frames (~0.36 s) showed `rms_s16=2767/2782/2584/8596` (`limited=792`), motivating the 200 ms + 20 ms startup settle ramp.
- **Quiet baseline (`t+225s..240s`, L3989–L4189)**: four consecutive 5 s intervals held steady at raw `18/18/17..19/19/18` (`-65.7..-65.2 dBFS`), boosted `281..293` (`-41.3..-41.0 dBFS`, `above005=0/1554..1595`, `limited=0`).
- **Speech intervals**: `t+160s` (`79/71/60` → `939`), `t+175s` (`76/82/70` → `1115`), and `t+270s..280s` (`77/84/80` → `1283`, `95/96/94` → `1513`, `85/84/83` → `1340`), reaching `+14.6 dB` over quiet with `< 0.05%` frames touching the soft limiter.
- **HAL window (`L4952`)**: `before=1030 hit=5896270 after=0 invalid=128 nonzero=5728336` (all misses occurred at session start; zero new misses over the next two minutes).

## Safari retest (historical `boot-54` procedure)

1. The historical test used **iPadOS (PDM Mic Test)**. For a current raw comparison select **iPadOS (PDM Raw 1x)** if available. Use only the live [WebRTC audio meter](https://webrtc.github.io/samples/src/content/getusermedia/volume/) in Safari. Avoid [screen recording](SCREEN_RECORDING.md) and audio export.
2. Tap **Start** and allow microphone access. Keep Safari in the foreground. If access fails, report the browser message and stop the test. Let startup settle for five seconds. Leave the tablet still for 15 seconds, gently rustle a tissue 2–3 cm from the tablet edge for 15 seconds without touching it, then leave it still for 15 seconds. No speech or loud sounds are needed. Note any change in **Instant** as text.
3. Tap **Stop**. Leave the tablet awake for at least two full five-second report cycles (allow 12–15 seconds) before shutdown. Check lock and wake after the wait. Inspect the matching boot log before another test.
4. Look for a rise in **Instant** during rustling and a return toward baseline in quiet. Compare complete intervals away from startup and phase boundaries. Check for changes in raw mono RMS and increasing HAL hits with nonzero frames. A brief startup change or a constant offset alone cannot establish microphone response.
5. After the last reader stops, require a matching increase in `stops`, `active=0`, no further frame growth in later reports and no new failures. Playback can keep the audio hardware on. A missing final receiver report leaves shutdown unverified. A later HAL update can include work completed around Stop.

## Boot 54 evidence

The tester reported a zero reading during quiet speech. The speech times within the log are unknown. Local `.cache/hw-logs/boot-54.log` contains `fydetab-pdm=1` at line 534. Lines 3335–4117 show 13 activity reports in session 1, each with nonzero mask 7 and no dropped tails. The first change bins are 3/4/3, followed by 12 intervals at 2/2/2. These bins cannot determine RMS or identify speech.

Lines 4116–4120 and 4182 show 2,938,313 receiver frames (about 61.2 s at 48 kHz), one start and stop, zero failures and an idle receiver. Of 2,938,308 requested HAL frames, 2,937,155 hit the ring (99.96%) and 2,842,432 of those were nonzero (96.78%). The misses (`before=1025 after=0 invalid=128`) were already present at line 3338 and did not increase. This rules out continuous zero filling at the HAL. It leaves the acoustic source, level and browser processing open.

The WebRTC sample [computes RMS for each input block](https://github.com/webrtc/samples/blob/gh-pages/src/content/getusermedia/volume/js/volume-meter-processor.js#L15-L33) and [displays the latest value every 200 ms with two decimal places](https://github.com/webrtc/samples/blob/gh-pages/src/content/getusermedia/volume/js/main.js#L40-L47). A block below 0.005 (about −46 dBFS) displays as 0.00. A short event can also fall between refreshes.

## Boot 52 evidence

Line numbers refer to local `.cache/hw-logs/boot-52.log`, identical to `latest.log` at inspection. Lines 403 and 534 identify build 21H461 and `fydetab-pdm=1`. The log does not independently confirm the menu number, kernel UUID, kernel or package hashes, or the browser reading. Lines 1084–1085 show audiomxd opening the service and loading Evb10Audio.driver once.

| Lines | reads_seen | starts | stops | frames | failures | active |
|---|---:|---:|---:|---:|---:|---:|
| 1994, 2154, 4425 | 0 | 0 | 0 | 0 | 0 | 0 |
| 4484 | 1546 | 1 | 0 | 199149 | 0 | 1 |
| 4525 | 3462 | 1 | 0 | 444442 | 0 | 1 |
| 4580 | 5357 | 1 | 0 | 686941 | 0 | 1 |
| 4621 | 7274 | 1 | 0 | 932431 | 0 | 1 |
| 4678 | 7688 | 1 | 1 | 985424 | 0 | 0 |

Input requests started, stopped and restarted at 4422, 4428 and 4431. Input and output stopped at 4624–4625. Lines 4677–4680 show zero overruns, 8371 plug-in writes, mix peak 4342 and four output gaps totaling 9816 frames. Safari closed its GPU connection at 5049. SpringBoard initiated shutdown at 5056 before audiomxd received signal 9 at 5069 and closed the service at 5075–5077.

**Why the old counters cannot locate the silence.** The PDM worker returns before the I2S input peak update in `FydetabAudio.cpp`. Thus `peak in 0` at 4483, 4524, 4579, 4620 and 4677 gives no PDM level. The PDM ReadInput branch in `Evb10AudioPlugIn.c` returns before legacy miss accounting. Its `in_miss 0` cannot exclude zero filling. Output writes and mix peak describe playback. A static source, cancellation during averaging, a timing mismatch and downstream processing remain possible.

## Reading the new diagnostics

### Receiver and activity

The worker reports boot totals about every five seconds while hardware runs and at hardware off. `reads_seen` counts distinct recent input-read timestamps observed by the worker. Callbacks can coalesce. A start request can accompany playback. Rising `starts` and `frames` establish receiver and FIFO progress even for silent data.

Each **PDM1 activity** line covers a single nonempty interval. A successful start assigns a new `session`. A periodic snapshot has `tail=0`. A nonempty remainder at stop has `tail=1`. Up to four pending tails survive rapid restarts. A rising cumulative `dropped` means the oldest tails were discarded.

- `frames` counts packed pairs in this interval. `comparisons` counts adjacent pairs within each FIFO drain, excluding drain boundaries. Diagnostics retain no raw samples between drains.
- `nonzero` is a bit mask for any nonzero value (left 1, right 2, mono 4). `changes=L/R/M` counts unequal adjacent values. Divide each by `comparisons` to compare unequal intervals. A static bias can set a bit with zero changes.
- `mean_abs_delta_bin=L/R/M` groups the mean absolute adjacent difference in signed 16-bit sample units. Bins 0 through 5 represent zero, (0,1), [1,8), [8,64), [64,512) and ≥512 respectively. Zero comparisons make change and bin readings unknown. These measure variation, not acoustic loudness.

### Gain and level

The driver defaults to 16× gain. The raw comparison entry sets `fydetab-mic-gain=1` to keep the original mono average. With gain enabled the driver multiplies weak mono values by 16 (about +24 dB) before writing the capture ring. Above an absolute input of 1024, a soft limiter progressively reduces gain. Digital gain can raise the noise floor. The board's OpenFyde UCM file `rockchip-dmic/HiFi.conf` lists `CaptureGain 3000` but does not establish the effective gain on this device.

Each **PDM1 level** line accompanies an activity interval of at least 128 frames. The diagnostics log only aggregate measurements.

- `gain` reports the configured multiplier. `rms_s16=L/R/M/O` gives the integer RMS of each channel, raw mono and ring output in S16 units. It includes any DC offset. The existing activity mask and changes still describe the original input.
- `blocks128` counts complete 128-frame blocks. The driver discards partial blocks at reports, restarts and discontinuities. `above005=raw/output` counts blocks at or above normalized RMS 0.005 before and after gain. These are estimates at the ring boundary. Browser processing, block alignment and refresh timing can change the displayed value.
- `limited` counts frames that entered the soft limiter. If that fraction is already high in quiet, reassess the signal and reduce gain before continuing.

If both channels respond but raw mono barely changes, check phase and channel selection. If raw mono and output rise together and many output blocks cross the threshold while the page stays at zero, inspect the CoreAudio client and Safari path. If the input stays flat even near the test sound, check the hardware source and signal level before increasing gain again.

### HAL read window

The optional extension reserves 128 bytes at control-page offset 1920 without changing the base ABI. On a mapping of at least 4096 bytes the PDM kernel publishes `cap` and a compatible HAL acknowledges with `ready`. Older peers skip reporting. **PDM1 HAL totals** accumulate per shared page across stops and reconnects. The kernel checks for changes about every five seconds independently of writes and hardware state. Explicit PDM tracing also repeats unchanged totals about every 15 seconds. Missing lines may mean unchanged totals or unavailable reporting. Never substitute zeros for missing data.

Subtract consecutive totals. Independent atomic reads can straddle callbacks, so allow a later report to settle. The first four counters partition counted input frames. Only `hit` copies from the ring.

| Field | Meaning |
|---|---|
| `before` | Requested frame precedes the retained session window. |
| `hit` | Frame falls inside the valid window, including genuine zero values. |
| `after` | Frame is at or beyond the published write end. |
| `invalid` | Invalid timing, inactive or changed session, failed demand check or empty window. |
| `nonzero` | Subset of hits with nonzero mono values. Do not add it to the frame total. |

Compare trends across several intervals. If mono varies but misses dominate, check sample time against the ring window. The HAL and worker snapshots need not align exactly.

## Capture path

The [PDM1 driver](../UniXNU-fydetabduo/package/FydetabAudio/FydetabPdm.h) uses controller `0xfe4c0000` and pin function 2 on `GPIO1_B3` (CLK1) and `GPIO1_B2` (SDI3). The board DTS (`linux-fydetabduo` d3afa2e, `rk3588s-fydetab_duo.dts` lines 742–747) maps path 0 to SDI3 via `<3 2 1 0>`. The codec declaration of six channels does not establish the number of populated microphones. The driver interprets each FIFO word as left low and right high. Physical channel assignment and phase remain unverified.

The intended clock is 1188 MHz / 4 × 128/12375 = 3.072 MHz assuming GPLL. Verify the parent independently. The driver selects zero in CLKSEL_CON36 bits 8:7. The local EDK2 RK3588.h lines 5252–5253 label zero AUPLL, and Linux `rk3588s-rockchip.dtsi` lines 1074–1082 assign AUPLL and RX DMA. Register readback alone cannot establish the actual pin frequency.

The audio worker reads a 128-word FIFO without DMA. It averages each pair of signed 16-bit samples into a mono stream at 48 kHz. See the [RK3588 TRM, Part 1, chapter 39](https://rockchip.fr/Rockchip%20RK3588%20TRM%20V1.0%20Part1.pdf#page=2276), pages 2276, 2280 and 2283–2284.

Both the combined GUI log entry and the raw comparison entry pass `fydetab-pdm=1`. Capture requires an active input stream and a recent CoreAudio input read. Playback alone leaves PDM1 idle. Stopping input clears the capture buffer and stops the receiver. A 100 ms read timeout also stops capture. A stalled FIFO or repeated overflow without progress for 100 ms mutes input until a new request.

## Build and test

The dual-boot menu has 15 entries. One diagnostic slot is shared by the microphone matrix (`FYDETAB_DIAG=mic`), raw gain (`pdm`, the packaging default), the [Bluetooth UART probe](BLUETOOTH_BRINGUP.md) (`uart9`) and the original audio diagnostic (`audio`). This setting only changes the manual diagnostic entry.

Run from the repository root on the build host.

```sh
c++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined UniXNU-fydetabduo/package/FydetabAudio/tests/test-pdm-host.cpp -o /tmp/test-pdm-host
/tmp/test-pdm-host
python3 -m unittest -v UniXNU-fydetabduo/tests/test-peripheral-modes.py
```

After rebuilding the kernel and the audio HAL with the matching trust cache, use the four-gate packager.

```sh
FYDETAB_DIAG=mic UniXNU-fydetabduo/scripts/pack-fydetabduo-esp.sh
```
