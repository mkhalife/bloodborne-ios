#!/usr/bin/env bash
# bloodborne-ios: one app. Builds bloodborne-launcher's iOS app with the game inside: the runtime
# core and GPU library (as scripts/build-app.sh), app/app_main.c built for the launcher
# (BB_IOS_IN_LAUNCHER: its Play calls bb_ios_start_game) and the recompiled library in the app's
# Frameworks; signs it with the player's Apple team and installs it (its Documents stay).
#   BB_IOS_TEAM=XXXXXXXXXX BB_IOS_DEVICE=<udid> [BB_IOS_BUNDLE_ID=<bundle-id>] [BB_LAUNCHER=<launcher checkout>] scripts/build-launcher.sh
# BB_IOS_BUNDLE_ID: the app's bundle identifier (default org.bloodborne-native.ios, the launcher's own).
# BB_LAUNCHER: the launcher to build (default launcher/; it needs npm ci there).
# BB_LAUNCHER_CONFIG: release (default) or debug. Release: the launcher's own code in the app's low
# address space is far smaller (debug: a 264 MB Bloodborne.debug.dylib), and the game needs that room.
set -euo pipefail
cd "$(dirname "$0")/.."
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}
: "${BB_IOS_TEAM:?the Apple team ID (Xcode → Settings → Accounts)}" "${BB_IOS_DEVICE:?the iPhone UDID (xcrun devicectl list devices)}"
bundle_id=${BB_IOS_BUNDLE_ID:-org.bloodborne-native.ios}
launcher=${BB_LAUNCHER:-$PWD/launcher}
config=${BB_LAUNCHER_CONFIG:-release}
"$BASH" runtime/scripts/ios/build-core.sh >/dev/null
"$BASH" runtime/scripts/ios/build-gpu.sh >/dev/null
deps=$PWD/runtime/deps/ios-arm64/lib gpu=$PWD/runtime/out/ios/gpu out=$PWD/out/launcher
mkdir -p "$out"
# The app's side of the game, for the launcher.
cc=(xcrun -sdk iphoneos clang -target arm64-apple-ios18.0 -O2 -g -DBB_IOS_IN_LAUNCHER -I"$PWD/runtime/deps/ios-arm64/include")
"${cc[@]}" -c app/app_log.c -o "$out/app_log.o"
"${cc[@]}" -c app/app_diag.c -o "$out/app_diag.o"
"${cc[@]}" -c app/app_main.c -o "$out/app_main.o"
"${cc[@]}" -fobjc-arc -c app/metal_test.m -o "$out/metal_test.o"
"${cc[@]}" -fobjc-arc -c app/orientation.m -o "$out/orientation.o"
rm -f "$out/libbbapp.a"
# Archive app_log.o first so constructor(100) runs before diagnostics (102) and library load (103).
xcrun -sdk iphoneos ar rcs "$out/libbbapp.a" "$out/app_log.o" "$out/app_diag.o" "$out/app_main.o" "$out/metal_test.o" "$out/orientation.o"
libs=(-Wl,-force_load,"$out/libbbapp.a" -Wl,-u,_bb_ios_start_game "$PWD/runtime/out/ios/libbbios.a"
      "$gpu/libbbgpu.a" "$gpu/third_party/sirit/src/libsirit.a"
      "$deps"/libspirv-cross-{msl,glsl,core}.a "$deps"/lib{fmt,miniz,xxhash}.a
      "$deps"/lib{avformat,avcodec,swscale,swresample,avutil}.a "$deps"/libboost_container.a "$deps/libSDL3.a")
frameworks=()
for f in Accelerate AVFoundation AudioToolbox CoreAudio CoreBluetooth CoreFoundation CoreGraphics CoreHaptics \
         CoreMedia CoreMotion CoreVideo Foundation GameController IOSurface Metal MetalFX OpenGLES \
         QuartzCore Security UIKit UniformTypeIdentifiers VideoToolbox; do frameworks+=(-framework "$f"); done
(cd "$launcher/src-tauri/gen/apple" &&
 xcodebuild -project bloodborne-launcher.xcodeproj -scheme bloodborne-launcher_iOS -configuration "$config" \
    -destination "id=$BB_IOS_DEVICE" -derivedDataPath "$out/xcode" -allowProvisioningUpdates \
    DEVELOPMENT_TEAM="$BB_IOS_TEAM" PRODUCT_BUNDLE_IDENTIFIER="$bundle_id" OTHER_LDFLAGS="\$(inherited) ${libs[*]} ${frameworks[*]} -lc++ -lz -lbz2 -liconv" \
    build 2>&1) | grep -E "error:|Undefined symbols|^  \"_|BUILD (SUCCEEDED|FAILED)" | head -40
app=$out/xcode/Build/Products/$config-iphoneos/Bloodborne.app
if [[ -n ${BB_IOS_IDENTITY:-} ]]; then
    identity=$BB_IOS_IDENTITY
else
    identity=""
    while read -r hash; do
        [[ -n $hash ]] || continue
        ou=$(security find-certificate -a -Z -p 2>/dev/null | python3 -c '
import re, subprocess, sys
target = sys.argv[1].upper()
blob = sys.stdin.read()
for block in blob.split("SHA-1 hash: "):
    if block.upper().startswith(target):
        m = re.search(r"-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----", block, re.S)
        if m:
            r = subprocess.run(["openssl", "x509", "-noout", "-subject"], input=m.group(0), text=True, capture_output=True)
            ou = re.search(r"OU\s*=\s*([^,/\n]+)", r.stdout)
            if ou:
                print(ou.group(1).strip())
            break
' "$hash" || true)
        if [[ $ou == "$BB_IOS_TEAM" ]]; then identity=$hash; break; fi
    done < <(security find-identity -v -p codesigning | awk '/Apple Development/ {print $2}')
    [[ -n $identity ]] || identity=$(security find-identity -v -p codesigning | awk -F'"' '/Apple Development/ {print $2; exit}')
fi
# The game's patch file: the game builds its patches from it at start (--patches -).
mkdir -p "$app/patches"
cp -f runtime/patches/Bloodborne.xml "$app/patches/"
if [[ -f data/pipelines-seen.bin ]]; then
    cp -f data/pipelines-seen.bin "$app/patches/"
else
    echo "warning: data/pipelines-seen.bin missing; removing stale bundled seed" >&2
    rm -f "$app/patches/pipelines-seen.bin"
fi
# The player's own recompiled library (scripts/ios/recomp.sh), when built; without it the game's
# code is interpreted. Both are added after Xcode signed the app, so it is signed again.
if [[ -f runtime/out/ios/librecomp.dylib ]]; then
    mkdir -p "$app/Frameworks"
    cp -f runtime/out/ios/librecomp.dylib "$app/Frameworks/"
    codesign --force --sign "$identity" "$app/Frameworks/librecomp.dylib"
fi
codesign --force --sign "$identity" --preserve-metadata=identifier,entitlements,requirements "$app"
xcrun devicectl device install app --device "$BB_IOS_DEVICE" "$app" 2>&1 | grep -E "App installed|rror"
