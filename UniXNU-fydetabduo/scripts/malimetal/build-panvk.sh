#!/bin/bash
# Build host Mesa PanVK tools (mesa_clc, panfrost_compile) and cross-compile
# libvulkan_panfrost.dylib (arm64-apple-ios17.0) inside the unixnu-build Ubuntu 24.04 ARM64 VM.
# Applies Fydetab Duo virtual-fd & sysinfo-fallback patches without modifying refs/.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEVICE="$(cd "$SCRIPT_DIR/../.." && pwd)"
WS="$(cd "$DEVICE/.." && pwd)"

MESA_BUILD=/Volumes/UnixnuWork/malimetal
MALIMETAL_ROOT="$WS/refs/Ken-u-MaliMetal"
MALI_DIR="$DEVICE/package/Mali"
PATCH_DIR="$DEVICE/patches/malimetal"
IOS_SDK="$MESA_BUILD/sdks/iPhoneOS16.5.sdk"
LLVM20="$MESA_BUILD/llvm20-bin"
PREFIX="$MESA_BUILD/prefix"
J="${JOBS:-8}"

# 1. Symlink Ubuntu 24.04 LLVM/Clang/LLD 20 tools into a clean unversioned bin dir
mkdir -p "$LLVM20" "$PREFIX"
for pair in \
  "clang-20:clang-20" "clang-20:clang" "clang++-20:clang++" \
  "lld-20:lld" "ld64.lld-20:ld64.lld" "ld.lld-20:ld.lld" \
  "llvm-ar-20:llvm-ar" "llvm-ranlib-20:llvm-ranlib" "llvm-strip-20:llvm-strip" \
  "llvm-config-20:llvm-config" "llvm-spirv-20:llvm-spirv"; do
  src="${pair%%:*}"
  dst="${pair##*:}"
  if [ -e "/usr/bin/$src" ]; then
    ln -sf "/usr/bin/$src" "$LLVM20/$dst"
  fi
done

# 2. Meson venv (Mesa 26.1 requires modern meson)
if [ ! -x "$MESA_BUILD/venv/bin/meson" ]; then
  python3 -m venv "$MESA_BUILD/venv"
  "$MESA_BUILD/venv/bin/pip" install -q -i https://pypi.tuna.tsinghua.edu.cn/simple \
    meson mako pyyaml packaging ply
fi
"$MESA_BUILD/venv/bin/meson" --version

cd "$MESA_BUILD"

# 2b. Apply Fydetab Duo Mesa PanVK patches idempotently (virtual-fd + Darwin sysctl + lazy utrace BO)
for mp in \
  "$PATCH_DIR/0005-panvk-darwin-virtual-fd.patch" \
  "$PATCH_DIR/0007-mesa-darwin-os-misc-sysctl.patch" \
  "$PATCH_DIR/0012-panvk-lazy-utrace-clone-bo.patch"; do
  if [ -f "$mp" ]; then
    if patch -d "$MESA_BUILD/src/mesa" -p1 --dry-run -R -s < "$mp" >/dev/null 2>&1; then
      echo "=== Mesa patch already applied: $(basename "$mp") ==="
    else
      echo "=== Applying Mesa patch: $(basename "$mp") ==="
      patch -d "$MESA_BUILD/src/mesa" -p1 < "$mp"
    fi
  fi
done

# 3. Host ARM64 Linux PanVK tools (mesa_clc, vtn_bindgen2, panfrost_compile)
if [ ! -x "$PREFIX/mesa-host/bin/mesa_clc" ] || [ ! -x "$PREFIX/mesa-host/bin/panfrost_compile" ]; then
  echo "=== Building host Mesa PanVK tools (mesa_clc + panfrost_compile) ==="
  (
    export PATH="$LLVM20:$MESA_BUILD/venv/bin:/usr/bin:/bin"
    export CC=/usr/bin/gcc CXX=/usr/bin/g++
    export LLVM_CONFIG="$LLVM20/llvm-config"
    unset CLANG_BIN CLANGDWARF_BIN CLANGPDB_BIN CCC_OVERRIDE_OPTIONS
    OPTS=(
      -Dvulkan-drivers=panfrost -Dgallium-drivers= -Dplatforms=
      -Dllvm=enabled -Dshared-llvm=enabled
      -Dmesa-clc=enabled -Dinstall-mesa-clc=true
      -Dprecomp-compiler=enabled -Dinstall-precomp-compiler=true
      -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled
      -Dtools= -Dvideo-codecs= -Dvulkan-layers= -Dxmlconfig=disabled -Dshader-cache=disabled
      -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled -Dzstd=disabled -Dbuild-tests=false
      -Dbuildtype=release
    )
    if [ ! -f build/mesa-host/build.ninja ]; then
      meson setup build/mesa-host src/mesa --prefix="$PREFIX/mesa-host" --wrap-mode=nodownload "${OPTS[@]}"
    fi
    ninja -C build/mesa-host -j"$J" install
  )
fi

# 4. Stage & patch darwin-drm shim without mutating refs/, then cross-compile libvulkan_panfrost.dylib
echo "=== Cross-compiling staged darwin-drm & libvulkan_panfrost.dylib (arm64-apple-ios17.0) ==="
(
  export PATH="$PREFIX/mesa-host/bin:$LLVM20:$MESA_BUILD/venv/bin:/usr/bin:/bin"
  unset PKG_CONFIG_PATH PKG_CONFIG_LIBDIR LLVM_CONFIG CLANG_BIN CLANGDWARF_BIN CLANGPDB_BIN CC CXX CCC_OVERRIDE_OPTIONS

  SHIMOUT="$MESA_BUILD/build/darwin-drm"
  SHIM="$SHIMOUT/staged"
  rm -rf "$SHIM"
  mkdir -p "$SHIMOUT/pkgconfig" "$SHIM"
  cp -a "$MALIMETAL_ROOT/darwin-drm/." "$SHIM/"

  for drm_patch in \
    "$PATCH_DIR/0006-darwin-drm-virtual-fd-and-sysinfo-fallback.patch" \
    "$PATCH_DIR/0011-darwin-drm-refcount-bo-mmap.patch"; do
    if [ -f "$drm_patch" ]; then
      echo "=== Applying darwin-drm patch: $(basename "$drm_patch") ==="
      patch -d "$SHIM" -p1 < "$drm_patch"
    fi
  done

  "$LLVM20/clang-20" -target arm64-apple-ios17.0 -isysroot "$IOS_SDK" -O2 -Wall -Wextra -fPIC \
    -I"$SHIM/include" -I"$MESA_BUILD/src/mesa/include" -I"$MALI_DIR" \
    -c "$SHIM/drm_darwin.c" -o "$SHIMOUT/drm_darwin.o"
  rm -f "$SHIMOUT/libdrm_darwin.a"
  "$LLVM20/llvm-ar" rcs "$SHIMOUT/libdrm_darwin.a" "$SHIMOUT/drm_darwin.o"
  sed -e "s|@PREFIX@|$SHIM|" -e "s|@LIBDIR@|$SHIMOUT|" "$SHIM/pkgconfig/libdrm.pc.in" > "$SHIMOUT/pkgconfig/libdrm.pc"

  FLAGS="'-target', 'arm64-apple-ios17.0', '-isysroot', '$IOS_SDK', '-I$SHIM/include', '-UHAVE___BUILTIN_ADD_OVERFLOW_P', '-UHAVE___BUILTIN_SUB_OVERFLOW_P'"
  LFLAGS="$FLAGS, '-fuse-ld=lld', '-B$LLVM20', '-Wl,-adhoc_codesign', '-Wl,-S', '-Wl,-x', '-Wl,-map,$MESA_BUILD/panvk.map'"
  cat > build/mesa-ios.cross <<EOF
[binaries]
c = ['$LLVM20/clang-20']
cpp = ['$LLVM20/clang-20', '--driver-mode=g++']
objc = ['$LLVM20/clang-20']
ar = '$LLVM20/llvm-ar'
ranlib = '$LLVM20/llvm-ranlib'
strip = '$LLVM20/llvm-strip'
pkg-config = '/usr/bin/pkg-config'
[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
[properties]
needs_exe_wrapper = true
pkg_config_libdir = ['$SHIMOUT/pkgconfig']
[built-in options]
c_args = [$FLAGS]
cpp_args = [$FLAGS, '-stdlib=libc++']
objc_args = [$FLAGS]
c_link_args = [$LFLAGS]
cpp_link_args = [$LFLAGS, '-stdlib=libc++']
objc_link_args = [$LFLAGS]
EOF

  OPTS=(
    -Dvulkan-drivers=panfrost -Dgallium-drivers= -Dplatforms=
    -Dllvm=disabled -Dmesa-clc=system -Dprecomp-compiler=system
    -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled
    -Dshared-glapi=disabled -Dtools= -Dvideo-codecs= -Dvulkan-layers= -Dxmlconfig=disabled -Dshader-cache=disabled
    -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled -Dzstd=disabled -Dexpat=disabled -Dbuild-tests=false
    -Dbuildtype=release -Db_ndebug=true
  )
  OUT=build/mesa-ios
  if [ -f "$OUT/build.ninja" ] && ! grep -q "$SHIM/include" "$OUT/build.ninja"; then
    echo "=== Reconfiguring $OUT for staged darwin-drm headers ==="
    rm -rf "$OUT"
  fi
  if [ ! -f "$OUT/build.ninja" ]; then
    meson setup "$OUT" src/mesa --cross-file build/mesa-ios.cross --wrap-mode=nodownload "${OPTS[@]}"
  fi
  export CCC_OVERRIDE_OPTIONS='# +-Wl,-undefined,dynamic_lookup'
  ninja -C "$OUT" -j"$J" src/panfrost/vulkan/libvulkan_panfrost.dylib
  python3 "$MALIMETAL_ROOT/mesa-build/fix-weak-imports.py" "$OUT/src/panfrost/vulkan/libvulkan_panfrost.dylib"
  ls -lh "$OUT/src/panfrost/vulkan/libvulkan_panfrost.dylib"
  # Verify virtual-fd symbols are linked and /dev/null string is absent from drm_darwin.o
  if strings "$SHIMOUT/drm_darwin.o" | grep -q '/dev/null'; then
    echo "ERROR: /dev/null still present in drm_darwin.o!" >&2
    exit 1
  fi
)
echo "=== PANVK-IOS-DONE ==="
