#!/usr/bin/env bash
# Собирает стенд во внешнем каталоге, не изменяя Android-приложение.
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd)
build=${1:?Specify a build directory outside the source tree}
mkdir -p "$build"
cd "$build"
sdk=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-"$HOME/android"}}
bt="$sdk/build-tools/36.1.0"
jar="$sdk/platforms/android-36/android.jar"
clang="$sdk/ndk/29.0.14206865/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang"
mkdir -p cls lib/arm64-v8a
"$clang" -Wall -Werror -Wno-unused-parameter -fPIC -shared -O2 "$src"/*.c -landroid -lmediandk -lEGL -lGLESv3 -ldl -lvulkan -llog -lm -o lib/arm64-v8a/libprobe.so
javac --release 11 -cp "$jar" -d cls "$src"/*.java "$src"/shared/*.java
"$bt/d8" --min-api 31 --lib "$jar" --output . cls/org/utunlab/cameragpu/*.class
"$bt/aapt" package -f -M "$src/AndroidManifest.xml" -I "$jar" -F temp.apk
zip -q temp.apk classes.dex lib/arm64-v8a/libprobe.so
"$bt/zipalign" -f 4 temp.apk unsigned.apk
if [[ ! -f test.jks ]]; then
    keytool -genkeypair -alias probe -keyalg RSA -keysize 2048 -validity 3650 -dname CN=CameraProbe -keystore test.jks -storepass android -keypass android
fi
"$bt/apksigner" sign --ks test.jks --ks-pass pass:android --out probe.apk unsigned.apk
