#!/bin/bash
# build.sh — builds static libpcap natively (Arch PC), then compiles every LocalBlaster .cc into build/LocalBlaster.
# Needs cmake + g++ in PATH. xxhash.h and the libpcap source come from the runner folder (one level up).
# Output: build/LocalBlaster
set -e
cd "$(dirname "$0")"
HERE="$(pwd)"
CC_ROOT="$(cd .. && pwd)"
PCAP_SRC="$CC_ROOT/libpcap"
PCAP_BUILD="$HERE/build/libpcap"
OUT="$HERE/build/LocalBlaster"

# libpcap: static only, no dbus, linux (AF_PACKET) capture, same options CMake used before
mkdir -p "$PCAP_BUILD"
cmake -S "$PCAP_SRC" -B "$PCAP_BUILD" \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=OFF \
    -DDISABLE_DBUS=ON \
    -DDISABLE_BLUETOOTH=ON \
    -DDISABLE_RDMA=ON \
    -DDISABLE_DPDK=ON \
    -DBUILD_WITH_LIBNL=OFF \
    -DPCAP_TYPE=linux
cmake --build "$PCAP_BUILD" --target pcap_static -j"$(nproc)"

LIBPCAP_A="$(find "$PCAP_BUILD" -name 'libpcap*.a' | head -n1)"
if [ -z "$LIBPCAP_A" ]; then
    echo "libpcap static lib not produced" >&2
    exit 1
fi

# daemon: every .cc in this folder, -O3, static libgcc/libstdc++, dl
g++ -O3 \
    -I"$HERE" -I"$CC_ROOT" -I"$PCAP_SRC" -I"$PCAP_BUILD" \
    "$HERE"/*.cc \
    -o "$OUT" \
    "$LIBPCAP_A" -ldl \
    -static-libgcc -static-libstdc++

echo "built $OUT"
