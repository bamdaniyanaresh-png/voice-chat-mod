#!/usr/bin/env bash
# Usage: ./build.sh <server-host> [port]
# Needs: cmake, ninja, zip, ANDROID_NDK_HOME set. Run on Linux/macOS/WSL.
set -euo pipefail
: "${ANDROID_NDK_HOME:?Set ANDROID_NDK_HOME to your NDK path}"
HOST="${1:-127.0.0.1}"
PORT="${2:-24454}"
# Optional: PRELOADER_ROOT=/path/to/preloader-android ./build.sh ...
EXTRA=()
[ -n "${PRELOADER_ROOT:-}" ] && EXTRA+=(-DPRELOADER_ANDROID_ROOT="$PRELOADER_ROOT")

cmake -S . -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 \
  -DCMAKE_BUILD_TYPE=Release \
  -DVC_SERVER_HOST="$HOST" -DVC_SERVER_PORT="$PORT" "${EXTRA[@]}"
cmake --build build --target voice_chat_mod

rm -rf dist && mkdir -p dist/voice-chat-mod
cp manifest.json dist/voice-chat-mod/
cp build/out/arm64-v8a/libvoice_chat_mod.so dist/voice-chat-mod/
(cd dist/voice-chat-mod && zip -qr ../voice-chat-mod.levipack .)
echo "Done: dist/voice-chat-mod.levipack"
