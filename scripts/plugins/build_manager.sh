#!/usr/bin/env bash
# build_manager.sh -- build the streaming SDK's plugin manager (plugins/capi) for Eclipse at a pinned commit
#
#   build_manager.sh --out <dir>                            for this computer
#   build_manager.sh --out <dir> --android <abi> --openssl <prefix>
#                                                           for Android (ANDROID_NDK_HOME; scripts/android/build_deps.sh
#                                                           calls it with the OpenSSL it built)
#
# Makes <dir>/include (the SDK's C headers) and <dir>/lib/libstreaming_plugins.so; pass <dir> to CMake as
# -DECLIPSE_STREAMING_PLUGINS. Needs git and cargo (Rust 1.85 or newer, with the target installed).
#
# The SDK's source is fetched, never copied into this repository.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SDK_URL=https://github.com/Nonary/Streaming-SDK.git
SDK_REV=14ae1e06fff6d01c440acecf71cd0bc0b88abe57
OUT=""; ABI=""; OPENSSL=""; API=28
while [ $# -gt 0 ]; do
    case "$1" in
        --out) OUT="$2"; shift 2 ;;
        --android) ABI="$2"; shift 2 ;;
        --openssl) OPENSSL="$2"; shift 2 ;;
        *) echo "usage: $0 --out <dir> [--android <abi> --openssl <prefix>]" >&2; exit 2 ;;
    esac
done
die() { echo "build_manager: $*" >&2; exit 1; }
[ -n "$OUT" ] || die "--out is required"
mkdir -p "$OUT/include" "$OUT/lib"; OUT="$(cd "$OUT" && pwd)"

SRC="${ECLIPSE_STREAMING_SDK_SOURCE:-$ROOT/build/streaming-sdk}"
if [ ! -d "$SRC/.git" ]; then
    git init -q "$SRC"
    git -C "$SRC" remote add origin "$SDK_URL"
fi
git -C "$SRC" cat-file -e "$SDK_REV^{commit}" 2>/dev/null || git -C "$SRC" fetch -q --depth 1 origin "$SDK_REV"
[ "$(git -C "$SRC" rev-parse -q --verify HEAD || true)" = "$SDK_REV" ] || git -C "$SRC" checkout -q --detach "$SDK_REV"

export CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-$ROOT/build/streaming-sdk-target}"
ARGS=(--release --locked -p streaming-plugins-c --manifest-path "$SRC/plugins/Cargo.toml")
# The library's own name goes into it: the Android loader and CMake's link step both look for exactly that.
export RUSTFLAGS="${RUSTFLAGS:-} -C link-arg=-Wl,-soname,libstreaming_plugins.so --remap-path-prefix=$SRC=/streaming-sdk"
BUILT="$CARGO_TARGET_DIR/release"
if [ -n "$ABI" ]; then
    case "$ABI" in
        arm64-v8a) TARGET=aarch64-linux-android; CLANG=aarch64-linux-android ;;
        armeabi-v7a) TARGET=armv7-linux-androideabi; CLANG=armv7a-linux-androideabi ;;
        x86_64) TARGET=x86_64-linux-android; CLANG=x86_64-linux-android ;;
        *) die "unknown ABI '$ABI'" ;;
    esac
    [ -f "$OPENSSL/lib/libcrypto.a" ] || die "--openssl must name a prefix with a static libcrypto"
    NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-${ANDROID_NDK_LATEST_HOME:-}}}"
    BIN="$(echo "$NDK"/toolchains/llvm/prebuilt/*/bin)"
    CC="$BIN/$CLANG$API-clang"
    [ -x "$CC" ] || die "set ANDROID_NDK_HOME to an Android NDK (no $CC)"
    KEY="${TARGET//-/_}"; UPPER="$(echo "$KEY" | tr a-z A-Z)"
    export "CC_$KEY=$CC" "AR_$KEY=$BIN/llvm-ar" "CARGO_TARGET_${UPPER}_LINKER=$CC"
    export "${UPPER}_OPENSSL_DIR=$OPENSSL" "${UPPER}_OPENSSL_STATIC=1"
    # 16 KB pages, as every library of the APK (scripts/android/build_deps.sh).
    RUSTFLAGS="$RUSTFLAGS -C link-arg=-Wl,-z,max-page-size=16384"
    ARGS+=(--target "$TARGET")
    BUILT="$CARGO_TARGET_DIR/$TARGET/release"
fi
cargo build "${ARGS[@]}"
rm -rf "$OUT/include"
cp -R "$SRC/client/include" "$OUT/include"
install -m644 "$BUILT/libstreaming_plugins.so" "$OUT/lib/libstreaming_plugins.so"
echo "plugin manager ready in $OUT (Streaming SDK $SDK_REV)"
