#!/usr/bin/env bash
# build.sh: Zygisk libs + Magisk zip -> dist/onn-syncler-fel-<version>.zip
set -euo pipefail
cd "$(dirname "$0")"
NDK=${NDK:-$HOME/android-ndk/android-ndk-r28c}
TC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
VER=$(sed -n 's/^version=//p' module/module.prop)
B=build; rm -rf $B; mkdir -p $B/zip/zygisk
for abi in armeabi-v7a:armv7a-linux-androideabi26 arm64-v8a:aarch64-linux-android26; do
  a=${abi%%:*}; t=${abi#*:}
  $TC/clang++ --target=$t -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -fno-exceptions -fno-rtti \
    -ffile-prefix-map="$PWD"=. -static-libstdc++ -Wall -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-s \
    jni/syncler_fel.cpp -o $B/zip/zygisk/$a.so -llog -ldl -landroid
done
cp module/module.prop $B/zip/
cp lib/libdvfelplay.so $B/zip/
if strings -a $B/zip/zygisk/*.so | grep -E "/home/|$(id -un)"; then echo "personal path in binary" >&2; exit 1; fi
(cd $B/zip && rm -f ../../dist/onn-syncler-fel-$VER.zip && zip -qr9 ../../dist/onn-syncler-fel-$VER.zip .)
ls -la dist/onn-syncler-fel-$VER.zip
