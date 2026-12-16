#!/bin/bash
set -euo pipefail
cd /work
export DEBIAN_FRONTEND=noninteractive
apt-get -qq update
apt-get -qq install -y --no-install-recommends clang lld llvm cmake ninja-build pkgconf python3 ruby perl bison flex gperf unifdef gettext libglib2.0-dev-bin xz-utils file make libxml2-utils libxml-parser-perl git ca-certificates
python3 /src/fetch.py /inputs
mkdir -p sysroot
if ! test -f sysroot/.ready; then
  while read -r digest path; do
    dpkg-deb -x "/inputs/${path##*/}" sysroot
  done < <(tr -d '\r' < /src/raspbian.lock)
  ln -snf usr/lib sysroot/lib
  touch sysroot/.ready
fi
if ! test -f wpewebkit-2.48.1/.ready; then
  tar xf /inputs/wpewebkit-2.48.1.tar.xz
  touch wpewebkit-2.48.1/.ready
fi
cmake -G Ninja -S wpewebkit-2.48.1 -B build \
 -DCMAKE_TOOLCHAIN_FILE=/src/armv6.cmake -DPORT=WPE -DCMAKE_BUILD_TYPE=Release \
 -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_LIBDIR=lib/arm-linux-gnueabihf \
 -DLIBEXEC_INSTALL_DIR=/usr/lib/arm-linux-gnueabihf/wpe-webkit-2.0 \
 -DCMAKE_CXX_FLAGS_RELEASE="-O1 -DNDEBUG" -DCMAKE_C_FLAGS_RELEASE="-O1 -DNDEBUG" \
 -DENABLE_ENCRYPTED_MEDIA=ON -DENABLE_THUNDER=OFF -DENABLE_MEDIA_SOURCE=ON \
 -DENABLE_WEB_AUDIO=ON -DENABLE_VIDEO=ON -DENABLE_JIT=OFF -DENABLE_WEBASSEMBLY=OFF \
 -DENABLE_DOCUMENTATION=OFF -DENABLE_INTROSPECTION=OFF -DENABLE_MINIBROWSER=OFF \
 -DENABLE_WEBDRIVER=OFF -DENABLE_GAMEPAD=OFF -DENABLE_SPEECH_SYNTHESIS=OFF \
 -DENABLE_WEB_RTC=OFF -DENABLE_MEDIA_RECORDER=OFF -DENABLE_MEDIA_STREAM=OFF \
 -DENABLE_JOURNALD_LOG=OFF -DUSE_ATK=OFF -DUSE_SKIA=OFF -DUSE_LIBBACKTRACE=OFF \
 -DUSE_AVIF=OFF -DUSE_JPEGXL=OFF -DUSE_SYSPROF_CAPTURE=OFF \
 -DENABLE_BUBBLEWRAP_SANDBOX=ON -DBWRAP_EXECUTABLE=/usr/bin/bwrap \
 -DDBUS_PROXY_EXECUTABLE=/usr/bin/xdg-dbus-proxy -DENABLE_WPE_PLATFORM=OFF
grep -E '^#define ENABLE_ENCRYPTED_MEDIA 1' build/cmakeconfig.h
ninja -C build -j4
DESTDIR=/work/stage cmake --install build --strip
lib=$(find stage -type f -name 'libWPEWebKit-2.0.so.*' -print -quit)
llvm-readelf -A "$lib" | head -70 || true
tar -C stage -czf /output/wpe-armv6-eme.tar.gz usr
sha256sum /output/wpe-armv6-eme.tar.gz
