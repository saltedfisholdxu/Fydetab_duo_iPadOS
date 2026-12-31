#!/bin/bash
# Build Rust metal2vulkan bridge (libnative_metal_bridge.a) natively on Apple Silicon macOS.
set -euo pipefail

MESA_BUILD=/Volumes/UnixnuWork/malimetal
MALIMETAL_ROOT=/Users/sftian/work/project/fydetab_duo_macOS/refs/Ken-u-MaliMetal
UNIXNU=/Users/sftian/work/project/fydetab_duo_macOS/refs/UniXNU
M2V=$MESA_BUILD/m2v
SDK=$MESA_BUILD/sdks/iPhoneOS16.5.sdk
LLVM=/opt/homebrew/opt/llvm/bin
OUT=$MESA_BUILD/bridge-out
BRIDGE_RS=$MALIMETAL_ROOT/metal-plugin/bridge/NativeMetalBridge.rs

# 1. Apply upstream AdrenoMetal d6ca655 patches + MaliMetal 8 MiB pool + YCbCr patches + Fydetab Duo board patches
echo "=== Applying metal2vulkan patches ==="
FYDETAB_M2V_PATCH_DIR=/Users/sftian/work/project/fydetab_duo_macOS/UniXNU-fydetabduo/patches/malimetal
if [ "${1:-}" = "--prepared" ]; then
  # Reuse the existing board build without resetting the external source tree.
  test "$(git -C "$M2V" rev-parse --short=8 HEAD)" = 720ef1ce
  git -C "$M2V" apply --reverse --check \
    "$FYDETAB_M2V_PATCH_DIR/0003-disable-tile-reach-capture-on-panvk.patch" \
    "$FYDETAB_M2V_PATCH_DIR/0004-apple-8mb-compiler-thread-stack.patch"
elif [ "$#" = 0 ]; then
  UNIXNU="$UNIXNU" M2V="$M2V" bash "$MALIMETAL_ROOT/metal-plugin/m2v-patches/apply.sh" "$M2V"
else
  echo "usage: $0 [--prepared]" >&2
  exit 2
fi
patches=(
  0003-disable-tile-reach-capture-on-panvk.patch
  0004-apple-8mb-compiler-thread-stack.patch
  0008-tile-rotated-bgra-copies.patch
  0009-coalesce-packed-staging-writeback.patch
  0013-m2v-bound-gpu-pools-and-first-block.patch
)
# AdrenoMetal 0022 adds a precision warning. Full test checkouts validate its
# catalogue entry. Sparse device builds omit the entire docs directory.
if [ -f "$M2V/docs/API.md" ]; then
  patches+=(0010-document-mipmap-precision-fallback.patch)
fi
for name in "${patches[@]}"; do
  patch="$FYDETAB_M2V_PATCH_DIR/$name"
  if [ "${1:-}" = "--prepared" ] && git -C "$M2V" apply --reverse --check "$patch" 2>/dev/null; then
    echo "Verified Fydetab Duo m2v patch: $name"
    continue
  fi
  git -C "$M2V" apply "$patch"
  echo "Applied Fydetab Duo m2v patch: $name"
done

# 2. Assemble AIR fixtures with LLVM 23 llvm-as
mkdir -p "$OUT"
unset CCC_OVERRIDE_OPTIONS
"$LLVM/llvm-as" -o "$OUT/runtime_examples.air" "$M2V/crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll"
"$LLVM/llvm-as" -o "$OUT/function_constant.air" "$M2V/crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll"
"$LLVM/llvm-as" -o "$OUT/scanout_convert.air" "$MALIMETAL_ROOT/metal-plugin/bridge/scanout_convert.ll"

RUNTIME_ID="$((git -C "$M2V" rev-parse HEAD; cd "$M2V" && find crates Cargo.toml -type f -not -path '*/target/*' | sort | xargs shasum -a 256) | shasum -a 256 | cut -c1-32)"
echo "RUNTIME_ID=$RUNTIME_ID"

# Full cross-crate fat LTO + single codegen unit (matches upstream Ken-u-MaliMetal; critical on iOS
# to keep shader compiler stack frames compact alongside 8 MiB compiler worker stacks).
if [ -z "${PROFILE_EXTRA+x}" ]; then
  PROFILE_EXTRA=$'lto = "fat"\ncodegen-units = 1'
fi
cat > "$OUT/Cargo.toml" <<TOML
[package]
name = "native-metal-bridge"
version = "0.1.0"
edition = "2024"
rust-version = "1.98"
[workspace]
[lib]
crate-type = ["staticlib"]
path = "$BRIDGE_RS"
[dependencies]
metal2vulkan = { path = "$M2V/crates/metal2vulkan", features = ["ash"] }
metal2vulkan-runtime = { path = "$M2V/crates/metal2vulkan-runtime" }
libc = "0.2"
sha2 = { version = "0.10", features = ["asm"] }
[profile.release]
panic = "unwind"
debug = 1
${PROFILE_EXTRA}
TOML

export NMB_FIXTURE_AIR="$OUT/runtime_examples.air"
export NMB_FC_AIR="$OUT/function_constant.air"
export NMB_SCANOUT_AIR="$OUT/scanout_convert.air"
export NMB_RUNTIME_ID="$RUNTIME_ID"
export IPHONEOS_DEPLOYMENT_TARGET=17.0
export SDKROOT="$SDK"
export CC_aarch64_apple_ios="$LLVM/clang"
export AR_aarch64_apple_ios="$LLVM/llvm-ar"
export CFLAGS_aarch64_apple_ios="-target arm64-apple-ios17.0 -isysroot $SDK"
export CARGO_TARGET_AARCH64_APPLE_IOS_LINKER="$LLVM/clang"
export CARGO_REGISTRIES_CRATES_IO_PROTOCOL=sparse

cd "$OUT"
cargo +1.98.0 build --release \
  --config 'source.crates-io.replace-with="rsproxy-sparse"' \
  --config 'source.rsproxy-sparse.registry="sparse+https://rsproxy.cn/index/"' \
  --manifest-path "$OUT/Cargo.toml" \
  --target aarch64-apple-ios \
  --target-dir "$OUT/target"

ls -lh "$OUT/target/aarch64-apple-ios/release/libnative_metal_bridge.a"
echo "=== BRIDGE-DONE ==="
