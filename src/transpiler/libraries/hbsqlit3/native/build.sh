#!/bin/bash
# Build SQLite3 Multiple Ciphers for HbSqlit3 on macOS and Linux: the
# counterpart of build.bat, from the same amalgamation
# (contrib/3rd/sqlite3/sqlite3.c) with the same flags, so the C# build
# opens EasiPOS's encrypted databases as 9.0 does.
#
# One library per architecture, which HbSqlit3 loads by the process's:
#   <arch>/libsqlite3mc.dylib   macOS (arm64, x64)
#   <arch>/libsqlite3mc.so      Linux (the machine's own architecture)
#
#   android-arm64/libsqlite3mc.so   Android, cross-built with the NDK
#                                   (ANDROID_NDK_ROOT; API ANDROID_API, 28)
#
#   ios-arm64/libsqlite3mc.dylib            iOS devices, built on macOS with Xcode
#   iossimulator-arm64/libsqlite3mc.dylib   the iOS simulator on an Apple-silicon Mac
#                                           (the oldest iOS: IOS_MIN, 15.0)
#     A library of its own name, which the app carries and HbSqlit3 loads by
#     that name. Not a static library in the app's program: looked up there,
#     the functions found are those of the SQLite iOS itself has loaded.
#
#   build.sh [arm64] [x64] [android-arm64] [ios-arm64] [iossimulator-arm64]
#                                            (default: the machine's architecture)
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE/../../../../../contrib/3rd/sqlite3/sqlite3.c"
if [ ! -f "$SRC" ]; then
    echo "ERROR: $SRC not found" >&2
    exit 1
fi

case "$(uname -m)" in
    arm64|aarch64) HOST=arm64 ;;
    x86_64|amd64)  HOST=x64 ;;
    *) echo "ERROR: no build for $(uname -m)" >&2; exit 1 ;;
esac
ARCHS="${*:-$HOST}"

FLAGS="-O2 -w -fPIC
    -DSQLITE_ENABLE_FTS3 -DSQLITE_ENABLE_FTS3_PARENTHESIS
    -DSQLITE_OMIT_DEPRECATED -DSQLITE_ENABLE_COLUMN_METADATA
    -DSQLITE_HAS_CODEC -DSQLITE_TEMP_STORE=2
    -DHAVE_CIPHER_AES_128_CBC=1 -DHAVE_CIPHER_AES_256_CBC=1
    -DHAVE_CIPHER_CHACHA20=1 -DHAVE_CIPHER_SQLCIPHER=1 -DHAVE_CIPHER_RC4=1"

for ARCH in $ARCHS; do
    mkdir -p "$HERE/$ARCH"
    if [ "$ARCH" = "android-arm64" ]; then
        if [ -z "${ANDROID_NDK_ROOT:-}" ]; then
            echo "ERROR: ANDROID_NDK_ROOT is not set" >&2
            exit 1
        fi
        NDK_CC="$(ls "$ANDROID_NDK_ROOT"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android"${ANDROID_API:-28}"-clang | head -1)"
        OUT="$HERE/$ARCH/libsqlite3mc.so"
        echo "Building $ARCH/libsqlite3mc.so ..."
        # 16 KB pages, which Android 15 and later may run with; bionic has
        # pthread and dl in its libc
        # shellcheck disable=SC2086
        "$NDK_CC" $FLAGS -shared -Wl,-z,max-page-size=16384 \
            -o "$OUT" "$SRC" -lm
    elif [ "$ARCH" = "ios-arm64" ] || [ "$ARCH" = "iossimulator-arm64" ]; then
        if [ "$(uname -s)" != "Darwin" ]; then
            echo "ERROR: $ARCH is built on macOS" >&2
            exit 1
        fi
        if [ "$ARCH" = "ios-arm64" ]; then
            IOS_SDK=iphoneos
            IOS_TARGET="arm64-apple-ios${IOS_MIN:-15.0}"
        else
            IOS_SDK=iphonesimulator
            IOS_TARGET="arm64-apple-ios${IOS_MIN:-15.0}-simulator"
        fi
        OUT="$HERE/$ARCH/libsqlite3mc.dylib"
        echo "Building $ARCH/libsqlite3mc.dylib ..."
        # shellcheck disable=SC2086
        xcrun --sdk "$IOS_SDK" clang $FLAGS -target "$IOS_TARGET" \
            -isysroot "$(xcrun --sdk "$IOS_SDK" --show-sdk-path)" \
            -dynamiclib -install_name @rpath/libsqlite3mc.dylib \
            -o "$OUT" "$SRC" -framework Security
    elif [ "$(uname -s)" = "Darwin" ]; then
        case "$ARCH" in
            arm64) CLANG_ARCH=arm64 ;;
            x64)   CLANG_ARCH=x86_64 ;;
            *) echo "ERROR: unknown architecture $ARCH" >&2; exit 1 ;;
        esac
        OUT="$HERE/$ARCH/libsqlite3mc.dylib"
        echo "Building $ARCH/libsqlite3mc.dylib ..."
        # shellcheck disable=SC2086
        clang $FLAGS -arch "$CLANG_ARCH" -dynamiclib \
            -install_name @rpath/libsqlite3mc.dylib \
            -o "$OUT" "$SRC" -framework Security
    else
        if [ "$ARCH" != "$HOST" ]; then
            echo "ERROR: on Linux only $HOST is built here" >&2
            exit 1
        fi
        OUT="$HERE/$ARCH/libsqlite3mc.so"
        echo "Building $ARCH/libsqlite3mc.so ..."
        # shellcheck disable=SC2086
        ${CC:-cc} $FLAGS -shared -o "$OUT" "$SRC" -lpthread -ldl -lm
    fi
    echo "  $OUT"
done
