#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# On macOS (the hosted system, or a Mac; Xcode or the command line tools): the hosted system's sound parts in dist/,
# which scripts/mk-macvm-disk.sh installs (docs/sound.md): XnuAudio.driver, the sound devices, and xnu-btaudio-stub
# with its launchd job. arm64e only: coreaudiod's driver service loads no other slice.
set -euo pipefail
cd "$(dirname "$0")"
CC="xcrun clang -arch arm64e -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror"
rm -rf dist XnuAudio.driver
mkdir -p dist/XnuAudio.driver/Contents/MacOS
cp Info.plist dist/XnuAudio.driver/Contents/
$CC -Wno-unused-parameter -bundle -framework CoreAudio -framework CoreFoundation -framework IOKit \
	-o dist/XnuAudio.driver/Contents/MacOS/XnuAudio XnuAudio.c
codesign --force --sign - dist/XnuAudio.driver
$CC -o dist/xnu-btaudio-stub xnu-btaudio-stub.c
codesign --force --sign - dist/xnu-btaudio-stub
cp org.xnulinux.btaudio-stub.plist dist/
echo "built $(pwd)/dist: $(ls dist | tr '\n' ' ')"
