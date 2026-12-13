#!/bin/bash
# build.sh
# Quick standalone build of netcon. Globs all *.cc in this folder.
# Auto-detects target: if this folder lives under an android tree, cross-compile;
# otherwise plain host g++. No flags needed.
# Usage: ./build.sh

set -e
HERE="$(cd "$(dirname "$0")" && pwd)"

SRC=$(find "$HERE" -maxdepth 1 -name '*.cc' -type f | sort)

if [[ "$HERE" == *"/android/"* ]] || [[ "$HERE" == *"/Admin/android/"* ]]; then
    MODE="--android"
else
    MODE="--pc"
fi

if [ "$MODE" == "--pc" ]; then
    echo "Building for PC (g++)..."
    g++ -std=c++17 -O2 -pthread $SRC -o netcon
    echo "→ ./netcon"
elif [ "$MODE" == "--android" ]; then
    NDK="${ANDROID_NDK_HOME:-$HOME/Android/Sdk/ndk}"
    CLANG=$(find "$NDK" -name 'aarch64-linux-android29-clang++' 2>/dev/null | head -1)
    if [ -z "$CLANG" ]; then
        echo "NDK clang++ not found — set ANDROID_NDK_HOME"; exit 1
    fi
    echo "Building for Android (aarch64) via $CLANG"
    "$CLANG" -std=c++17 -O2 -pthread -static-libstdc++ -fPIE -pie $SRC -o netcon
    echo "→ ./netcon (android)"
fi