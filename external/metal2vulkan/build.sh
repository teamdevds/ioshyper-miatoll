#!/bin/bash
# external/metal2vulkan/build.sh: Metal on Vulkan for the window server and apps (the Metal plug-in's GPU path,
# boot-arg metal_m2v=1): UniXNU's AdrenoMetal frontend (Objective-C++) over steelbrain's metal2vulkan (Rust) over Turnip
#   -> $EXT/m2v/out/frontend.o and $EXT/m2v/out/libadreno_metal_bridge.a, which darwin/userland/metal27.sh links into
#      the Metal plug-in (HakiosMetal)
#
# Sources (all fetched):
#   AdrenoMetal   https://github.com/UniXNU/AdrenoMetal at 243d63c (MIT), with adrenometal-243d63c.patch: upstream HakiOS's
#                 iOS 16 SDK changes (tools/m2v/adrenometal-ios16.patch) and ours (Turnip surface naming, rotated
#                 surfaces, video surfaces, grey+alpha images, GPU wait limits)
#   metal2vulkan  https://github.com/steelbrain/metal2vulkan at 624bab3 (GPL-2.0-or-later / LGPL-3.0-or-later), with
#                 metal2vulkan-624bab3.patch: AdrenoMetal's bridge/patches/00*.patch, upstream HakiOS's
#                 tools/m2v/metal2vulkan-hakios.patch and ours (YCbCr on Turnip, GPU wait limits)
#   Rust crates   from crates.io, at the versions of Cargo.lock
#   Vulkan headers  Mesa's include/ (external/turnip/build.sh fetches Mesa)
# ios16-compat.h: upstream HakiOS's (tools/m2v): what AdrenoMetal takes from the iPadOS 17 SDK that 16.5's has not.
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
HERE=$EXT_DIR/metal2vulkan
RUST=1.99.1           # the Rust release the phone's build used
export PATH=$HOME/.cargo/bin:$PATH
ext_need llvm sdk git
command -v rustup > /dev/null || ext_die "no rustup (https://rustup.rs)"
# the installed toolchain that is Rust $RUST with the iOS target, by its name ($RUST, or stable / the default when that
# is $RUST): only installed ones are asked (rustup run would install a missing one without a word)
RUSTUP_TOOLCHAIN=
for tc in $(rustup toolchain list | awk '{print $1}'); do
	[ "$(rustup run "$tc" rustc --version 2>/dev/null | awk '{print $2}')" = $RUST ] || continue
	# (miatoll port: a linked toolchain -- Rust's standalone installer, rustup toolchain link -- has no target list; its
	# sysroot holding the iOS standard library says the same)
	[ -d "$(rustup run "$tc" rustc --print sysroot 2>/dev/null)/lib/rustlib/aarch64-apple-ios" ] || continue
	RUSTUP_TOOLCHAIN=$tc; break
done
[ -n "$RUSTUP_TOOLCHAIN" ] || ext_die "no Rust $RUST with the iOS target: rustup toolchain install $RUST --target aarch64-apple-ios"
export RUSTUP_TOOLCHAIN
M2V_PIN=624bab3918de5b978e1101517abca2b4fa426565
AM_PIN=243d63cf43305a85c8119b66b49cb7df4b30b019
MESA=$EXT/turnip/mesa
[ -f "$MESA/include/vulkan/vulkan.h" ] || ext_die "no Mesa in $MESA: external/turnip/build.sh first"
B=$EXT/m2v
A=$B/AdrenoMetal; S=$B/metal2vulkan
mkdir -p "$B/out" "$B/obj" "$B/bridge"
ext_git https://github.com/UniXNU/AdrenoMetal.git $AM_PIN "$A" "$HERE/adrenometal-243d63c.patch"
ext_git https://github.com/steelbrain/metal2vulkan.git $M2V_PIN "$S" "$HERE/metal2vulkan-624bab3.patch"
cd "$B"
"$LLVM/llvm-as" -o obj/runtime_examples.air $S/crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll
"$LLVM/llvm-as" -o obj/function_constant.air $S/crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll
"$LLVM/llvm-as" -o obj/scanout_convert.air $A/shaders/scanout_convert.ll
cat > bridge/Cargo.toml <<EOF
[package]
name = "adreno-metal-bridge"
version = "0.1.0"
edition = "2024"
rust-version = "1.98"
[workspace]
[lib]
crate-type = ["staticlib"]
path = "$A/bridge/NativeMetalBridge.rs"
[dependencies]
metal2vulkan = { path = "$S/crates/metal2vulkan", features = ["ash"] }
metal2vulkan-runtime = { path = "$S/crates/metal2vulkan-runtime" }
libc = "0.2"
sha2 = { version = "0.10", features = ["asm"] }
[profile.release]
panic = "unwind"
debug = 1
lto = "fat"
codegen-units = 1
EOF
cp "$HERE/Cargo.lock" bridge/Cargo.lock
CC_aarch64_apple_ios=$LLVM/clang CFLAGS_aarch64_apple_ios="-target arm64-apple-ios16.0 -isysroot $SDK" \
AR_aarch64_apple_ios=$LLVM/llvm-ar IPHONEOS_DEPLOYMENT_TARGET=16.0 SDKROOT=$SDK \
NMB_RUNTIME_ID=$(echo $M2V_PIN | cut -c1-32) NMB_FIXTURE_AIR=$B/obj/runtime_examples.air \
NMB_FC_AIR=$B/obj/function_constant.air NMB_SCANOUT_AIR=$B/obj/scanout_convert.air \
	cargo build --locked --release --manifest-path bridge/Cargo.toml --target aarch64-apple-ios --target-dir target > cargo.log 2>&1 ||
	{ grep -E '^error|^warning: unused' -A6 cargo.log | head -40; tail -15 cargo.log; ext_die "cargo failed ($B/cargo.log)"; }
cp target/aarch64-apple-ios/release/libadreno_metal_bridge.a out/
"$LLVM/clang++" -target arm64-apple-ios16.0 -isysroot $SDK -O2 -std=c++17 -fobjc-arc -Wno-deprecated-declarations \
	-include "$HERE/ios16-compat.h" -I $A -I "$MESA/include" \
	-x objective-c++ -c $A/NativeBridgeMetalFrontend.mm -o out/frontend.o
echo "  metal2vulkan: $B/out: frontend.o ($(stat -c %s out/frontend.o) bytes), libadreno_metal_bridge.a ($(stat -c %s out/libadreno_metal_bridge.a) bytes)"
