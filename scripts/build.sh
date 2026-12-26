#!/usr/bin/env bash
set -euo pipefail
PROJ="$(cd "$(dirname "$0")/.." && pwd)"
TOOLS_DIR="${TOOLS_DIR:-$PROJ/tools}"
OUT_DIR="$PROJ/build"
mkdir -p "$TOOLS_DIR" "$OUT_DIR/fdk_obj"

ZIG="${ZIG:-$(command -v zig || true)}"
if [ -z "$ZIG" ]; then
    echo "Error: zig (0.13.0) not found in PATH." >&2
    exit 1
fi

MB_DIR="$TOOLS_DIR/mbedtls"
if [ ! -f "$MB_DIR/library/x509.c" ]; then
    git clone --depth 1 --branch v2.28.9 https://github.com/Mbed-TLS/mbedtls.git "$MB_DIR"
    git -C "$MB_DIR" apply "$PROJ/patches/mbedtls-utctime.patch"
fi

FDK_DIR="$TOOLS_DIR/fdk-aac"
if [ ! -d "$FDK_DIR/libAACenc/src" ]; then
    git clone --depth 1 --branch v2.0.3 https://github.com/mstorsjo/fdk-aac.git "$FDK_DIR"
fi

FDK_LIB="$OUT_DIR/libfdk_full.a"
if [ ! -f "$FDK_LIB" ]; then
    echo "Building libfdk_full.a (arm-linux-musleabi)..."
    FDK_INCS=(
        "-I$FDK_DIR/libAACenc/include" "-I$FDK_DIR/libAACdec/include"
        "-I$FDK_DIR/libFDK/include" "-I$FDK_DIR/libMpegTPEnc/include"
        "-I$FDK_DIR/libMpegTPDec/include" "-I$FDK_DIR/libSBRenc/include"
        "-I$FDK_DIR/libSBRdec/include" "-I$FDK_DIR/libSACenc/include"
        "-I$FDK_DIR/libSACdec/include" "-I$FDK_DIR/libArithCoding/include"
        "-I$FDK_DIR/libDRCdec/include" "-I$FDK_DIR/libSYS/include"
        "-I$FDK_DIR/libPCMutils/include"
    )
    OBJS=()
    for sd in libAACenc/src libAACdec/src libFDK/src libMpegTPEnc/src libMpegTPDec/src \
              libSBRenc/src libSBRdec/src libSACenc/src libSACdec/src \
              libArithCoding/src libDRCdec/src libSYS/src libPCMutils/src; do
        for src in "$FDK_DIR/$sd"/*.cpp; do
            [ -f "$src" ] || continue
            base="$(basename "$src" .cpp)"
            parent="$(basename "$(dirname "$src")")"
            obj="$OUT_DIR/fdk_obj/${parent}_${base}.o"
            OBJS+=("$obj")
            if [ ! -f "$obj" ]; then
                "$ZIG" c++ -target arm-linux-musleabi -mcpu=cortex_a7 -Os -fno-exceptions -fno-rtti \
                    -ffunction-sections -fdata-sections -Wno-narrowing -Wno-unused-value -Wno-deprecated-declarations \
                    "${FDK_INCS[@]}" -c "$src" -o "$obj"
            fi
        done
    done
    "$ZIG" ar rcs "$FDK_LIB" "${OBJS[@]}"
fi

CARPLAY_SRCS=(
    "$PROJ/carplay/cp_aac_fdk.c" "$PROJ/carplay/cp_audio.c" "$PROJ/carplay/cp_crypto.c"
    "$PROJ/carplay/cp_frame.c" "$PROJ/carplay/cp_pair.c" "$PROJ/carplay/cp_plist.c"
    "$PROJ/carplay/cp_rtsp.c" "$PROJ/carplay/cp_screen.c" "$PROJ/carplay/cp_session.c"
    "$PROJ/carplay/cp_srp.c" "$PROJ/carplay/cp_tlv.c"
    "$PROJ/carplay/third_party/monocypher/monocypher.c"
    "$PROJ/carplay/third_party/monocypher/monocypher-ed25519.c"
)
APP_SRCS=(
    "$PROJ/src/iap2_link.c" "$PROJ/src/aap_tls.c" "$PROJ/src/aap_hu.c"
    "$PROJ/src/bt_hfp_dbus.c" "$PROJ/src/bt_rfcomm.c" "$PROJ/src/hid_touch.c"
    "$PROJ/src/main_aa2cp.c"
)

echo "Linking $OUT_DIR/aa2cp-u2ac..."
"$ZIG" c++ -target arm-linux-musleabi -mcpu=cortex_a7 -static -Os \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,-s \
    -x c -Wall -Wno-unused-function -Wno-unused-parameter -Wno-unused-result -D_GNU_SOURCE \
    "-I$PROJ/carplay" "-I$PROJ/carplay/third_party/libtommath" "-I$PROJ/carplay/third_party/monocypher" \
    "-I$MB_DIR/include" "-I$FDK_DIR/libAACenc/include" "-I$FDK_DIR/libAACdec/include" "-I$FDK_DIR/libSYS/include" \
    "-I$PROJ/src" -o "$OUT_DIR/aa2cp-u2ac" \
    "${CARPLAY_SRCS[@]}" "$PROJ"/carplay/third_party/libtommath/*.c "$MB_DIR"/library/*.c "${APP_SRCS[@]}" \
    -x none "$FDK_LIB" -lpthread -lm
ls -lh "$OUT_DIR/aa2cp-u2ac"
