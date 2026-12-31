#!/bin/bash
# Link NativeMaliMetal.bundle, pack NGPUADD2 NativeMaliMetal.addon, build owner TrustCache bundle,
# update board.toml, and package Phase 3B 256 MiB ESP payload. Runs inside unixnu-build VM.
set -euo pipefail

# Cross-link in the Linux VM even when ESP packaging runs on the Mac.
if (( $# > 1 )) || [[ $# == 1 && $1 != --plugin-only ]]; then
  echo "usage: $0 [--plugin-only]" >&2
  exit 2
fi

export PATH="/opt/unixnu-linux/bin:/opt/unixnu-linux/llvm/bin:/opt/unixnu-linux/XcodeDefault.xctoolchain/usr/bin:/usr/bin:/bin"
MESA_BUILD=/Volumes/UnixnuWork/malimetal
MALIMETAL_ROOT=/Users/sftian/work/project/fydetab_duo_macOS/refs/Ken-u-MaliMetal
DEVICE=/Users/sftian/work/project/fydetab_duo_macOS/UniXNU-fydetabduo
UNIXNU=/Users/sftian/work/project/fydetab_duo_macOS/refs/UniXNU
MALI_DIR=$DEVICE/package/Mali
SDK=$MESA_BUILD/sdks/iPhoneOS16.5.sdk
LLVM20=$MESA_BUILD/llvm20-bin
ICD=$MESA_BUILD/build/mesa-ios/src/panfrost/vulkan/libvulkan_panfrost.dylib
BRIDGE=$MESA_BUILD/bridge-out/target/aarch64-apple-ios/release/libnative_metal_bridge.a
OUT=$MESA_BUILD/plugin-out
BUNDLE=$OUT/NativeMaliMetal.bundle
AUDIO_EXE=/Volumes/UnixnuWork/audio-out/Evb10Audio.driver/Evb10Audio
AUDIO_ADDON=/Volumes/UnixnuWork/audio-out/audio.addon

[ -f "$ICD" ] || { echo "ERROR: missing $ICD" >&2; exit 1; }
[ -f "$BRIDGE" ] || { echo "ERROR: missing $BRIDGE" >&2; exit 1; }
for input in "$AUDIO_EXE" "$AUDIO_ADDON"; do
  [ -s "$input" ] || { echo "ERROR: missing $input" >&2; exit 1; }
done

unset CCC_OVERRIDE_OPTIONS LLVM_CONFIG CLANG_BIN CC CXX
rm -rf "$OUT"
mkdir -p "$BUNDLE"

echo "=== [1/4] Patching NativeMaliMetalPlugin.mm & frontend, linking NativeMaliMetal.bundle ==="
PATCHED_PLUGIN="$OUT/NativeMaliMetalPlugin.patched.mm"
PATCHED_FRONTEND="$OUT/NativeBridgeMetalFrontend.patched.mm"
python3 - "$MALIMETAL_ROOT/metal-plugin/NativeMaliMetalPlugin.mm" "$PATCHED_PLUGIN" \
          "$MESA_BUILD/frontend/NativeBridgeMetalFrontend.mm" "$PATCHED_FRONTEND" <<'PY'
import sys
from pathlib import Path

src = Path(sys.argv[1]).read_text()
old = '''bool clientProcess() {
    // Which of the posters is the one on the lock screen depends on the Data volume (a fresh one picks the collections / photos posters, an older
    // one the Aegir and Kaleidoscope ones), so every poster extension of the system gets a device; the idle ones never ask for it.
    static const char *const names[] = {
        "SpringBoard", "PosterBoard", "WidgetRenderer_D", "AegirPoster", "KaleidoscopePoster", "CollectionsPoster", "PhotosPosterProvider", "MercuryPosterExtension",
        "GradientPosterExtension", "EmojiPosterExtension", "ExtragalacticPoster", "HelloPosterExtension",
        "PridePosterExtension", "UnityPosterExtension", "iconservicesagent", "Preferences"};
    for (const char *name : names)
        if (strcmp(getprogname(), name) == 0)
            return true;
    return false;
}'''

new = '''bool clientProcess() {
    const char *prog = getprogname();
    if (!prog || !prog[0])
        return false;
    // Honor boot-arg mali-plugin-grant=ALL|* or comma-separated process list (matching exact name or
    // 16-char XNU proc_selfname prefix, so Safari/WebKit.GPU/Photos/Widgets all get a Metal device).
    char grant[256] = {};
    if (bootArgValue("mali-plugin-grant", grant, sizeof grant) && grant[0]) {
        const size_t progLen = strlen(prog);
        const char *p = grant;
        while (*p) {
            while (*p == ',' || *p == ' ')
                ++p;
            if (!*p)
                break;
            const char *end = p;
            while (*end && *end != ',' && *end != ' ')
                ++end;
            const size_t len = static_cast<size_t>(end - p);
            if ((len == 1 && p[0] == '*') || (len == 3 && memcmp(p, "ALL", 3) == 0))
                return true;
            if (len == progLen && memcmp(p, prog, len) == 0)
                return true;
            if (len == 16 && progLen > 16 && memcmp(p, prog, 16) == 0)
                return true;
            p = end;
        }
    }
    static const char *const names[] = {
        "SpringBoard", "PosterBoard", "WidgetRenderer_D", "WidgetRenderer_Default",
        "AegirPoster", "KaleidoscopePoster", "CollectionsPoster", "PhotosPosterProvider",
        "MercuryPosterExtension", "GradientPosterExtension", "EmojiPosterExtension",
        "ExtragalacticPoster", "HelloPosterExtension", "PridePosterExtension", "UnityPosterExtension",
        "iconservicesagent", "Preferences",
        "MobileSafari", "com.apple.WebKit.GPU", "com.apple.WebKit.WebContent", "MobileSlideShow"};
    for (const char *name : names)
        if (strcmp(prog, name) == 0)
            return true;
    return false;
}'''

assert old in src, 'clientProcess() anchor not found in NativeMaliMetalPlugin.mm'
src = src.replace(old, new, 1)

# Fix double "com.apple.com.apple.WebKit.GPU" cache directory prefix for XPC services whose progname already starts with "com.apple."
old_cache = '''        if (const passwd *user = getpwuid(getuid()); user && user->pw_dir && user->pw_dir[0]) {
            snprintf(candidates[4], sizeof candidates[4] - 16, "%s/Library/Caches/com.apple.%s", user->pw_dir, getprogname());
            mkdir(candidates[4], 0700);
            strlcat(candidates[4], "/", sizeof candidates[4]);
        }'''
new_cache = '''        if (const passwd *user = getpwuid(getuid()); user && user->pw_dir && user->pw_dir[0]) {
            const char *prog = getprogname();
            const char *prefix = (prog && strncmp(prog, "com.apple.", 10) == 0) ? "" : "com.apple.";
            snprintf(candidates[4], sizeof candidates[4] - 16, "%s/Library/Caches/%s%s", user->pw_dir, prefix, prog ? prog : "unknown");
            mkdir(candidates[4], 0700);
            strlcat(candidates[4], "/", sizeof candidates[4]);
        }'''
assert old_cache in src, 'cache dir anchor not found in NativeMaliMetalPlugin.mm'
src = src.replace(old_cache, new_cache, 1)

# Clarify fallback log when a writable cache dir already tried opening the device (do not skip fallback in case Seatbelt allows access(W_OK) yet blocks O_CREAT).
old_loop = '''        static const unsigned order[] = {4, 0, 1, 2, 3};
        for (unsigned i : order) {
            if (device)
                break;
            if (!candidates[i][0])
                continue;
            strlcat(candidates[i], leaf, sizeof candidates[i]);
            mkdir(candidates[i], 0700);
            if (access(candidates[i], W_OK) != 0) {
                mlog("metal: cache directory %d (%s) is not writable", i, candidates[i]);
                continue;
            }
            mlog("metal: +%llu ms, opening %s with cache %s", (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000 - began), icd, candidates[i]);
            native_bridge_metal_set_console([](const char *text) { mlog("fe: %s", text); });
            @try {
                device = native_bridge_metal_open(icd, candidates[i], registryID, missing);
            } @catch (NSException *exception) {
                mlog("metal: native_bridge_metal_open threw %s", exception.reason.UTF8String);
                device = nil;
            }
        }
        if (!device) {
            // No directory the process may write (a sandboxed extension): the runtime may run without its shader cache then (translator patch 0017).
            setenv("METAL2VULKAN_SHADER_CACHE_OPTIONAL", "1", 1);
            const char *fallback = candidates[4][0] ? candidates[4] : candidates[0][0] ? candidates[0] : candidates[1][0] ? candidates[1] : "/var/mobile/tmp/m2v";
            mlog("metal: no writable cache directory: opening without a shader cache (%s)", fallback);'''
new_loop = '''        static const unsigned order[] = {4, 0, 1, 2, 3};
        bool triedWritable = false;
        for (unsigned i : order) {
            if (device)
                break;
            if (!candidates[i][0])
                continue;
            strlcat(candidates[i], leaf, sizeof candidates[i]);
            mkdir(candidates[i], 0700);
            if (access(candidates[i], W_OK) != 0) {
                mlog("metal: cache directory %d (%s) is not writable", i, candidates[i]);
                continue;
            }
            triedWritable = true;
            mlog("metal: +%llu ms, opening %s with cache %s", (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000 - began), icd, candidates[i]);
            native_bridge_metal_set_console([](const char *text) { mlog("fe: %s", text); });
            @try {
                device = native_bridge_metal_open(icd, candidates[i], registryID, missing);
            } @catch (NSException *exception) {
                mlog("metal: native_bridge_metal_open threw %s", exception.reason.UTF8String);
                device = nil;
            }
        }
        if (!device) {
            // No directory the process may write (or cache open failed): retry without disk shader cache (translator patch 0017).
            setenv("METAL2VULKAN_SHADER_CACHE_OPTIONAL", "1", 1);
            const char *fallback = candidates[4][0] ? candidates[4] : candidates[0][0] ? candidates[0] : candidates[1][0] ? candidates[1] : "/var/mobile/tmp/m2v";
            mlog(triedWritable ? "metal: retrying without a shader cache (%s)" : "metal: no writable cache directory: opening without a shader cache (%s)", fallback);'''
assert old_loop in src, 'cache loop anchor not found in NativeMaliMetalPlugin.mm'
src = src.replace(old_loop, new_loop, 1)

# Default NATIVE_METAL_SCHED_WAIT=1 and M2V_YCBCR_FILTER=device when Seatbelt (com.apple.WebKit.GPU)
# blocks sysctlbyname("kern.bootargs") in bootArgValue(), preventing unfinished/black IOSurface handoff.
old_sched = '''            char wait[8];
            if (bootArgValue("mali-sched-wait", wait, sizeof wait) && (!server || wait[0] == '2'))
                setenv("NATIVE_METAL_SCHED_WAIT", wait, 1);
        }
        {
            // mali-ycbcr-filter=device: a linear sample of a converted two-plane YCbCr texture (the wallpaper) is the device's own filter of the
            // converted image's texels, as every other texture's is, and not Metal's filter emulated exactly in the fragment function (about 570
            // instructions a sample: on the board at 750 MHz the wallpaper's full-screen pass took 22.5 ms with the emulation, 7.9 ms without).
            // Unset (or =exact): the emulation (m2v-patches/0101, bind/plan/slots.rs).
            char filter[16];
            if (bootArgValue("mali-ycbcr-filter", filter, sizeof filter))
                setenv("M2V_YCBCR_FILTER", filter, 0);'''
new_sched = '''            char wait[8];
            if (bootArgValue("mali-sched-wait", wait, sizeof wait)) {
                setenv("NATIVE_METAL_SCHED_WAIT", wait, 1);
            } else {
                setenv("NATIVE_METAL_SCHED_WAIT", "1", 1);
            }
        }
        {
            // mali-ycbcr-filter=device: a linear sample of a converted two-plane YCbCr texture (the wallpaper) is the device's own filter of the
            // converted image's texels, as every other texture's is, and not Metal's filter emulated exactly in the fragment function (about 570
            // instructions a sample: on the board at 750 MHz the wallpaper's full-screen pass took 22.5 ms with the emulation, 7.9 ms without).
            // Unset (or =exact): the emulation (m2v-patches/0101, bind/plan/slots.rs).
            char filter[16];
            if (bootArgValue("mali-ycbcr-filter", filter, sizeof filter))
                setenv("M2V_YCBCR_FILTER", filter, 0);
            else if (!server)
                setenv("M2V_YCBCR_FILTER", "device", 0);'''
assert old_sched in src, 'sched-wait/ycbcr-filter anchor not found in NativeMaliMetalPlugin.mm'
src = src.replace(old_sched, new_sched, 1)

# Skip presenterThread when VOP2 direct scanout is active (avoids wasted Mali IOKit connection + 20s poll timeout).
old_pres = '''        if (device && server) {
            pthread_t thread;
            if (pthread_create(&thread, nullptr, presenterThread, (void *)CFBridgingRetain(device)) == 0)
                pthread_detach(thread);
        }'''
new_pres = '''        if (device && server && !bootArgHas("rk3588-vop-direct=1")) {
            pthread_t thread;
            if (pthread_create(&thread, nullptr, presenterThread, (void *)CFBridgingRetain(device)) == 0)
                pthread_detach(thread);
        }'''
assert old_pres in src, 'presenterThread anchor not found in NativeMaliMetalPlugin.mm'
src = src.replace(old_pres, new_pres, 1)

# backboardd's timeline reader advances the cursor for every complete record.
# Leave room for mlog's "tl " prefix so the final record survives MALI_LOG.
old_timeline = '''        char text[240];
        while (native_bridge_metal_timeline(&cursor, text, sizeof text))'''
assert src.count(old_timeline) == 1, 'timelineThread anchor not found'
src = src.replace(old_timeline, old_timeline.replace('[240]', '[sizeof(mali_log_in::text) - 3]'))

# Belt-and-suspenders alongside IOMFBNumLayers=1 in NativeLegacyDisplay: disable QuartzCore detached hardware
# overlay planes inside backboardd before IOMFBDisplay initializes.
old_ctor = '''__attribute__((constructor)) void bundleLoaded() {
    mlog("metal: bundle loaded in %s (pid %d)", getprogname(), getpid());'''
new_ctor = '''__attribute__((constructor)) void bundleLoaded() {
    if (strcmp(getprogname(), "backboardd") == 0)
        setenv("CA_DISABLE_DETACHED", "1", 0);
    mlog("metal: bundle loaded in %s (pid %d)", getprogname(), getpid());'''
assert old_ctor in src, 'bundleLoaded anchor not found in NativeMaliMetalPlugin.mm'
src = src.replace(old_ctor, new_ctor, 1)

# Emit compact Metal status telemetry every 5s for MobileSlideShow so client draw/commit/pipeline counts are visible.
old_mem = '''        char text[150];
        if (timing && timing(text, sizeof text))
            mlog("calls:%s", text);
        sleep(1);'''
new_mem = '''        char text[150];
        if (timing && timing(text, sizeof text))
            mlog("calls:%s", text);
        if ((i % 5) == 4 && strcmp(getprogname(), "MobileSlideShow") == 0) {
            char st[256];
            native_bridge_metal_status(st, sizeof st);
            mlog("status: %.180s", st);
            // Keep all ten bridge counters, including wait time and cache writes.
            uint64_t work[10] = {};
            if (native_bridge_metal_work_stats(work))
                mlog("status: vkpipe n=%llu failed=%llu total=%llums max=%llums, msg info %llu warn %llu, hit %llu miss %llu",
                     (unsigned long long)work[0], (unsigned long long)work[4], (unsigned long long)(work[1] / 1000),
                     (unsigned long long)(work[2] / 1000), (unsigned long long)work[5], (unsigned long long)work[6],
                     (unsigned long long)work[7], (unsigned long long)work[8]);
        }
        sleep(1);'''
assert old_mem in src, 'memoryThread anchor not found in NativeMaliMetalPlugin.mm'
src = src.replace(old_mem, new_mem, 1)

Path(sys.argv[2]).write_text(src)
print(f'Patched NativeMaliMetalPlugin.mm -> {sys.argv[2]}')

# Patch NativeBridgeMetalFrontend.mm:
# 1. Switch sys_dcache_flush_mode from legacy vm_region_64 (MIG 3824, blocked by GPU.sb) to mach_vm_region (MIG 4816).
# 2. Implement iOS 17 private SPI NBLibrary newFunctionWithName:constantValues:pipelineLibrary:error: (mediaserverd).
fe_src = Path(sys.argv[3]).read_text()
fe_vm_old = '''static void sys_dcache_flush_mode(void *start, size_t length, bool cleanReadOnly) {
 uint64_t ctr;
 __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
 const size_t line = 4u << ((ctr >> 16) & 0xf);
 // Writable pages get DC CIVAC (clean + invalidate). Read-only pages only get DC CVAC (clean to PoC, legal at EL0
 // without write permission) when cleanReadOnly is set (once per IOSurface seed change or no-copy buffer creation),
 // avoiding re-cleaning static read-only wallpapers/atlases on every frame.
 uintptr_t from = (uintptr_t)start;
 const uintptr_t to = from + length;
 while (from < to) {
  vm_address_t address = from;
  vm_size_t size = 0;
  vm_region_basic_info_data_64_t info;
  mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t object = MACH_PORT_NULL;
  if (vm_region_64(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &object) != KERN_SUCCESS || address >= to) break;'''
fe_vm_new = '''extern "C" kern_return_t mach_vm_region(vm_map_read_t, mach_vm_address_t *, mach_vm_size_t *, vm_region_flavor_t, vm_region_info_t,
 mach_msg_type_number_t *, mach_port_t *);
static void sys_dcache_flush_mode(void *start, size_t length, bool cleanReadOnly) {
 uint64_t ctr;
 __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
 const size_t line = 4u << ((ctr >> 16) & 0xf);
 // Writable pages get DC CIVAC (clean + invalidate). Read-only pages only get DC CVAC (clean to PoC, legal at EL0
 // without write permission) when cleanReadOnly is set (once per IOSurface seed change or no-copy buffer creation),
 // avoiding re-cleaning static read-only wallpapers/atlases on every frame.
 uintptr_t from = (uintptr_t)start;
 const uintptr_t to = from + length;
 while (from < to) {
  mach_vm_address_t address = from;
  mach_vm_size_t size = 0;
  vm_region_basic_info_data_64_t info;
  mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t object = MACH_PORT_NULL;
  if (mach_vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &object) != KERN_SUCCESS || address >= to) break;'''
assert fe_vm_old in fe_src, 'sys_dcache_flush_mode anchor not found in NativeBridgeMetalFrontend.mm'
fe_src = fe_src.replace(fe_vm_old, fe_vm_new, 1)

fe_old = '''- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values error:(NSError **)error {
 return [self nb_newFunctionWithName:name constantValues:values zeroRest:NO error:error];
}'''
fe_new = '''- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values error:(NSError **)error {
 return [self nb_newFunctionWithName:name constantValues:values zeroRest:NO error:error];
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values pipelineLibrary:(id)pipelineLibrary error:(NSError **)error {
 (void)pipelineLibrary;
 return [self newFunctionWithName:name constantValues:values error:error];
}'''
assert fe_old in fe_src, 'NBLibrary anchor not found in NativeBridgeMetalFrontend.mm'
fe_src = fe_src.replace(fe_old, fe_new, 1)

# 3. Backport fillBaseLimits() from upstream UniXNU/AdrenoMetal so _MTLDevice's [device limits] struct
# is populated from gAnswers (fixes MobileSlideShow / PhotosUIFoundation !PXPixelSizeAreaIsZero(roundedSize)
# crash caused by maxTextureWidth2D/Height2D reading 0x0 directly from [device limits]).
fe_lim_old = '''- (void)initLimits {}'''
fe_lim_new = '''- (void)initLimits {fillBaseLimits(self);}'''
assert fe_lim_old in fe_src, 'initLimits anchor not found in NativeBridgeMetalFrontend.mm'
fe_src = fe_src.replace(fe_lim_old, fe_lim_new, 1)

fe_cls_old = '''@implementation NBDeviceMethods'''
fe_cls_new = '''static void fillBaseLimits(id device);
@implementation NBDeviceMethods'''
assert fe_cls_old in fe_src, '@implementation NBDeviceMethods anchor not found in NativeBridgeMetalFrontend.mm'
fe_src = fe_src.replace(fe_cls_old, fe_cls_new, 1)

fe_inst_old = '''static void installAnswers(Class cls) {'''
fe_inst_new = '''static void fillBaseLimits(id device) {
 Class base=objc_getClass("_MTLDevice");
 SEL limitsSel=sel_registerName("limits");
 if(!base || !device || ![device isKindOfClass:base] || !class_getInstanceMethod(base,limitsSel))return;
 uint8_t *limits=((uint8_t *(*)(id,SEL))objc_msgSend)(device,limitsSel);
 const ptrdiff_t at=limits-(uint8_t *)(__bridge void *)device;
 const ptrdiff_t instance=(ptrdiff_t)class_getInstanceSize(base);
 if(!limits || at<=0 || at>=instance)return;
 ptrdiff_t end=instance;bool found=false;
 unsigned count=0;Ivar *ivars=class_copyIvarList(base,&count);
 for(unsigned i=0;i<count;i++) {
  const ptrdiff_t offset=ivar_getOffset(ivars[i]);
  if(offset==at)found=true;
  else if(offset>at && offset<end)end=offset;
 }
 free(ivars);
 if(!found || end-at<8)return;
 const size_t size=(size_t)(end-at);
 unsigned filled=0;
 for(const auto &answer:gAnswers) {
  const char *name=sel_getName(answer.first);
  if(strncmp(name,"max",3) && strncmp(name,"min",3))continue;
  Method own=class_getInstanceMethod(object_getClass(device),answer.first),original=class_getInstanceMethod(base,answer.first);
  if(!own || !original || method_getTypeEncoding(own)[0]!='Q' || method_getNumberOfArguments(original)!=2)continue;
  NSUInteger (*getter)(id,SEL)=(NSUInteger (*)(id,SEL))method_getImplementation(original);
  for(size_t offset=0;offset+4<=size;offset+=4) {
   uint32_t saved;memcpy(&saved,limits+offset,4);
   const uint32_t marker=0x5a17c000u|(uint32_t)(offset&0xfff);
   memcpy(limits+offset,&marker,4);
   const NSUInteger seen=getter(device,answer.first);
   memcpy(limits+offset,&saved,4);
   if((uint32_t)seen!=marker || (seen>>32)!=0)continue;
   bool wide=false;
   if(offset+8<=size) {
    uint32_t next,one=1;memcpy(&next,limits+offset+4,4);
    memcpy(limits+offset,&marker,4);memcpy(limits+offset+4,&one,4);
    wide=(getter(device,answer.first)>>32)==1;
    memcpy(limits+offset,&saved,4);memcpy(limits+offset+4,&next,4);
   }
   const uint64_t value=answer.second;
   if(wide)memcpy(limits+offset,&value,8);
   else {const uint32_t narrow=value>UINT32_MAX?UINT32_MAX:(uint32_t)value;memcpy(limits+offset,&narrow,4);}
   ++filled;
   break;
  }
 }
 if(gConsole) {
  char msg[128];
  snprintf(msg,sizeof msg,"native-metal: base limits: %u fields of %zu bytes filled from the device's answers",filled,size);
  gConsole(msg);
 }
}
static void installAnswers(Class cls) {'''
assert fe_inst_old in fe_src, 'installAnswers anchor not found in NativeBridgeMetalFrontend.mm'
fe_src = fe_src.replace(fe_inst_old, fe_inst_new, 1)

# Also ensure fillBaseLimits runs right after [cls new] in case _MTLDevice -init does not invoke initLimits before _MTLAddDevice.
fe_new_old = ''' gDeviceObject=[cls new];'''
fe_new_new = ''' gDeviceObject=[cls new];
 fillBaseLimits(gDeviceObject);'''
assert fe_new_old in fe_src, 'gDeviceObject=[cls new] anchor not found in NativeBridgeMetalFrontend.mm'
fe_src = fe_src.replace(fe_new_old, fe_new_new, 1)

# 4. Backport missing HFR/CAMetalLayer & Render/Blit encoder overrides from upstream AdrenoMetal:
#    - presentDrawable:afterMinimumDuration: (ProMotion / HFR CAMetalLayer & PXGMetalView presentation)
#    - setVertexTextures:withRange:, setViewports:count:, setScissorRects:count: (prevent silent _MTLRenderCommandEncoder no-ops)
#    - copyFromTexture:sourceSlice:sourceLevel:toTexture:destinationSlice:destinationLevel:sliceCount:levelCount:
fe_pres_old = '''- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time {[self addCompletedHandler:^(id<MTLCommandBuffer>){[drawable presentAtTime:time];}];}'''
fe_pres_new = '''- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time {[self addCompletedHandler:^(id<MTLCommandBuffer>){[drawable presentAtTime:time];}];}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {
 [self addCompletedHandler:^(id<MTLCommandBuffer>){[drawable presentAfterMinimumDuration:duration];}];
}'''
assert fe_pres_old in fe_src, 'presentDrawable:atTime: anchor not found in NativeBridgeMetalFrontend.mm'
fe_src = fe_src.replace(fe_pres_old, fe_pres_new, 1)

fe_vtex_old = '''- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {[self texture:t index:i stage:1];}'''
fe_vtex_new = '''- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {[self texture:t index:i stage:1];}
- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self texture:t[k] index:r.location+k stage:1];
}'''
assert fe_vtex_old in fe_src, 'setVertexTexture anchor not found in NativeBridgeMetalFrontend.mm'
fe_src = fe_src.replace(fe_vtex_old, fe_vtex_new, 1)

fe_vp_old = '''- (void)setScissorRect:(MTLScissorRect)r {
 const std::array<uint64_t,4> values={r.x,r.y,r.width,r.height};
 if(dumpMaybe(self.commandBuffer) && dumpShown(self.dumpDraws+1))dumpLine(self.commandBuffer,[NSString stringWithFormat:@"pass %u scissor %lu,%lu %lux%lu",self.commandBuffer.dumpPasses,
                                                 (unsigned long)r.x,(unsigned long)r.y,(unsigned long)r.width,(unsigned long)r.height]);
 if(gDrawStats)[self noteState:kDSViewport key:1 object:nullptr value:hashBytes(values.data(),sizeof values)];
 ENCODE([self check:nmb_render_set_scissor(self.handle,values.data()) what:"setScissorRect"]);
}'''
fe_vp_new = fe_vp_old + '''
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)count {
 if(!v || !count){[self.commandBuffer refuse:@"invalid viewport array"];return;}
 [self setViewport:v[0]];
}
- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)count {
 if(!r || !count){[self.commandBuffer refuse:@"invalid scissor array"];return;}
 [self setScissorRect:r[0]];
}'''
assert fe_vp_old in fe_src, 'setScissorRect anchor not found in NativeBridgeMetalFrontend.mm'
fe_src = fe_src.replace(fe_vp_old, fe_vp_new, 1)

fe_blit_old = '''- (void)copyFromTexture:(id<MTLTexture>)s toTexture:(id<MTLTexture>)d {
 if(![self textures:NB_OBJECTS(s,d) count:2])return;
 const NSUInteger levels=MIN(s.mipmapLevelCount,d.mipmapLevelCount),slices=MIN(s.arrayLength,d.arrayLength);
 for(NSUInteger slice=0;slice<slices;slice++)for(NSUInteger level=0;level<levels;level++) {
  MTLSize size=MTLSizeMake(MAX(s.width>>level,(NSUInteger)1),MAX(s.height>>level,(NSUInteger)1),MAX(s.depth>>level,(NSUInteger)1));
  [self copyFromTexture:s sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0,0,0) sourceSize:size toTexture:d destinationSlice:slice
       destinationLevel:level destinationOrigin:MTLOriginMake(0,0,0)];
 }
}'''
fe_blit_new = fe_blit_old + '''
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
              toTexture:(id<MTLTexture>)d destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
             sliceCount:(NSUInteger)sc levelCount:(NSUInteger)lc {
 if(![self textures:NB_OBJECTS(s,d) count:2])return;
 for(NSUInteger slice=0;slice<sc;slice++)for(NSUInteger level=0;level<lc;level++) {
  const NSUInteger srcLevel=sl+level;
  MTLSize size=MTLSizeMake(MAX(s.width>>srcLevel,(NSUInteger)1),MAX(s.height>>srcLevel,(NSUInteger)1),MAX(s.depth>>srcLevel,(NSUInteger)1));
  [self copyFromTexture:s sourceSlice:ss+slice sourceLevel:srcLevel sourceOrigin:MTLOriginMake(0,0,0) sourceSize:size
              toTexture:d destinationSlice:ds+slice destinationLevel:dl+level destinationOrigin:MTLOriginMake(0,0,0)];
 }
}'''
assert fe_blit_old in fe_src, 'copyFromTexture:toTexture: anchor not found in NativeBridgeMetalFrontend.mm'
fe_src = fe_src.replace(fe_blit_old, fe_blit_new, 1)

# 5. Defer didSchedule until GPU completion + flushSurfaces for backboardd compute dispatches
#    (QuartzCore rgb_to_420f screen-recording NV12 conversion), so waitUntilScheduled never hands
#    the IOSurface to AppleAVE2Driver before the CbCr shadow writeback completes (fixes all-green
#    screen recordings without adding latency to normal 60 Hz render compositing).
fe_sched_old = ''' if(schedWaitOn() && (schedWaitMode()==2 || !gCountsSurfaceUse) && !self.failedLocally && _surfaces.count) {'''
fe_sched_new = ''' if(schedWaitOn() && (schedWaitMode()==2 || !gCountsSurfaceUse || encodedWork.dispatches>0) && !self.failedLocally && _surfaces.count) {'''
assert fe_src.count(fe_sched_old) == 1, 'didSchedule schedWaitOn anchor not found in NativeBridgeMetalFrontend.mm'
fe_src = fe_src.replace(fe_sched_old, fe_sched_new, 1)

Path(sys.argv[4]).write_text(fe_src)
print(f'Patched NativeBridgeMetalFrontend.mm -> {sys.argv[4]}')
PY

"$LLVM20/clang-20" -target arm64-apple-ios17.0 -isysroot "$SDK" -O2 -g0 -std=c++17 -fobjc-arc \
  -Wall -Wextra -Wno-deprecated-declarations -Wno-unused-parameter -Wno-unused-variable \
  -Wno-unused-function -Wno-unused-but-set-variable \
  -I"$MESA_BUILD/frontend" -I"$MALIMETAL_ROOT/metal-plugin/frontend" -I"$MALI_DIR" \
  -bundle -fuse-ld=lld -B"$LLVM20" -Wl,-adhoc_codesign -Wl,-dead_strip \
  -x objective-c++ \
    "$PATCHED_PLUGIN" \
    "$PATCHED_FRONTEND" \
  -x none "$BRIDGE" \
  -lobjc -lc++ \
  -framework Foundation -framework Metal -framework IOSurface \
  -framework ImageIO -framework CoreGraphics \
  -o "$BUNDLE/NativeMaliMetal"

cp -f "$ICD" "$BUNDLE/libvulkan_panfrost.dylib"
python3 - "$BUNDLE/Info.plist" <<'PY'
import plistlib, sys
open(sys.argv[1], 'wb').write(plistlib.dumps(dict(
    CFBundleIdentifier='io.github.ken-u.NativeMaliMetal',
    CFBundleExecutable='NativeMaliMetal',
    CFBundlePackageType='BNDL',
    CFBundleVersion='1',
    CFBundleShortVersionString='1',
    NSPrincipalClass='NativeMaliMetalDevice',
    MinimumOSVersion='17.0',
), fmt=plistlib.FMT_XML))
PY
ls -lh "$BUNDLE"

echo "=== [2/4] Packing NGPUADD2 NativeMaliMetal.addon ==="
python3 - "$BUNDLE" "$OUT/NativeMaliMetal.addon" <<'PY'
import struct, sys, zlib
from pathlib import Path
bundle = Path(sys.argv[1])
output = Path(sys.argv[2])
exe = ('NativeMaliMetal', 'libvulkan_panfrost.dylib')
pad = lambda d: d + bytes(-len(d) % 8)
files = []
for p in sorted(x for x in bundle.rglob('*') if x.is_file()):
    mode = 0o755 if p.name in exe else 0o644
    files.append(('addons/NativeMaliMetal.bundle/' + p.relative_to(bundle).as_posix(), mode, p.read_bytes()))
body = b''
for name, mode, data in files:
    enc = name.encode() + b'\0'
    packed = zlib.compress(data, 9)
    body += struct.pack('<IIQQ', len(enc), mode, len(data), len(packed)) + pad(enc) + pad(packed)
blob = b'NGPUADD2' + struct.pack('<IIQ', len(files), 0, 24 + len(body)) + body
output.write_bytes(blob)
for name, mode, data in files:
    print(f'{mode:o} {len(data):>10} {name}')
print(f'wrote {output}: {len(files)} files, {len(blob)} bytes')
PY
cp -f "$OUT/NativeMaliMetal.addon" "$OUT/NativeMaliMetal-only.addon"

TRUST_INPUTS=("$BUNDLE/NativeMaliMetal" "$BUNDLE/libvulkan_panfrost.dylib")
echo "=== [2b/4] Merging Evb10Audio.driver addon into NativeMaliMetal.addon ==="
python3 - "$OUT/NativeMaliMetal.addon" "$OUT/NativeMaliMetal-only.addon" "$AUDIO_ADDON" <<'PY'
import struct, sys
from pathlib import Path
seen, body = set(), b''
for p in sys.argv[2:]:
    data = Path(p).read_bytes()
    assert data[:8] == b'NGPUADD2'
    count, _, total = struct.unpack_from('<IIQ', data, 8)
    assert total == len(data)
    at = 24
    for _ in range(count):
        nlen, _, _, packed = struct.unpack_from('<IIQQ', data, at)
        start = at; at += 24
        name = data[at:at + nlen - 1].decode()
        assert name not in seen, f'duplicate {name}'
        seen.add(name)
        at += ((nlen + 7) & ~7) + ((packed + 7) & ~7)
        body += data[start:at]
Path(sys.argv[1]).write_bytes(b'NGPUADD2' + struct.pack('<IIQ', len(seen), 0, 24 + len(body)) + body)
print(f'merged {sys.argv[1]}: {len(seen)} files')
PY
TRUST_INPUTS+=("$AUDIO_EXE")

echo "=== [3/4] Building owner TrustCache bundle ==="
TRUST_OUT=/Volumes/XW-Data/fydetab-unixnu/artifacts/owner-mali-trust.bundle
TRUST_LOG="$(python3 "$DEVICE/scripts/make-owner-trust-bundle.py" \
  --original /Volumes/XW-Data/fydetab-unixnu/artifacts/original-static-system.bundle \
  --output "$TRUST_OUT" \
  "${TRUST_INPUTS[@]}")"
echo "$TRUST_LOG"
SHA="$(echo "$TRUST_LOG" | sed -n 's/^sha256 \([0-9a-f]\{64\}\)$/\1/p')"
[ -n "$SHA" ] || { echo "ERROR: failed to read trust bundle sha256" >&2; exit 1; }

python3 - "$DEVICE/board.toml" "$SHA" <<'PY'
import re, sys, tomllib
from pathlib import Path
p = Path(sys.argv[1])
sha = sys.argv[2]
text = p.read_text()
orig = '7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7'
new_tc = f'trust_cache_sha256 = [\n  "{orig}",\n  "{sha}",\n]'
text, n = re.subn(r'trust_cache_sha256\s*=\s*\[[^\]]*\]', new_tc, text, count=1)
assert n == 1, 'failed to update trust_cache_sha256'
parsed = tomllib.loads(text)
cmdline = ' '.join(parsed['payload']['kernel_args']).encode()
assert len(cmdline) < 880, f'kernel_args too long: {len(cmdline)} bytes'
p.write_text(text)
print(f'Updated board.toml: trust_cache_sha256={sha}, cmdline_len={len(cmdline)}')
PY

python3 "$DEVICE/scripts/build-bluetooth-bootstrap.py"
if [[ ${1:-} == --plugin-only ]]; then
  echo "Plugin and owner TrustCache ready. ESP has not been packaged."
  exit 0
fi
echo "=== [4/4] Building & 4-Gate verifying Phase 3B 256 MiB ESP payload ==="
bash "$DEVICE/scripts/pack-fydetabduo-esp.sh" --publish
echo "=== STAGE-3B-COMPLETE ==="
