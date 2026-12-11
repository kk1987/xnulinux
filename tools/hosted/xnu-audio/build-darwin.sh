#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# On macOS (Xcode or the command line tools): the hosted system's audio parts in dist/, which scripts/mk-macvm-disk.sh
# installs: XnuAudio.driver (the HAL plug-in) and xnu-btaudio-stub. arm64e only: coreaudiod's driver service is arm64e
# and loads arm64e plug-ins only.
set -euo pipefail
cd "$(dirname "$0")"
CC="xcrun clang -arch arm64e -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror"
rm -rf dist; mkdir -p dist/XnuAudio.driver/Contents/MacOS
$CC -bundle -o dist/XnuAudio.driver/Contents/MacOS/XnuAudio XnuAudio.c -framework CoreAudio -framework CoreFoundation
cp Info.plist dist/XnuAudio.driver/Contents/
codesign -f -s - dist/XnuAudio.driver
$CC -o dist/xnu-btaudio-stub xnu-btaudio-stub.c
codesign -f -s - dist/xnu-btaudio-stub
cp org.xnulinux.btaudio-stub.plist dist/
echo "built: $(ls dist | tr '\n' ' ')"
