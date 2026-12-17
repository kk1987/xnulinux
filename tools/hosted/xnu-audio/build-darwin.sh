#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# On macOS (Xcode or the command line tools): XnuAudioUDP.driver in dist/, the UDP sound devices, to install next to
# tools/hosted/xnu-sound's XnuAudio.driver (README.md). arm64e only: coreaudiod's driver service loads no other slice.
set -euo pipefail
cd "$(dirname "$0")"
CC="xcrun clang -arch arm64e -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror"
rm -rf dist; mkdir -p dist/XnuAudioUDP.driver/Contents/MacOS
$CC -bundle -o dist/XnuAudioUDP.driver/Contents/MacOS/XnuAudioUDP XnuAudio.c -framework CoreAudio -framework CoreFoundation
cp Info.plist dist/XnuAudioUDP.driver/Contents/
codesign -f -s - dist/XnuAudioUDP.driver
echo "built: $(ls dist | tr '\n' ' ')"
