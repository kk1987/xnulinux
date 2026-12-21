#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# On macOS: dist/XnuSoundLoop.app, the recorder (xnu-sound-loop-rec.c), to copy to ~/Applications. It is an app
# because macOS lets an app record once allowed (it asks on the screen, on the first run) and never a program started
# over ssh. A new build is a new program to macOS, which asks again. loopback.py builds the analyzer itself.
set -euo pipefail
cd "$(dirname "$0")"
A=dist/XnuSoundLoop.app/Contents
rm -rf dist; mkdir -p $A/MacOS
xcrun clang -O2 -Wall -Wextra -Werror -Wno-unused-parameter -o $A/MacOS/XnuSoundLoop xnu-sound-loop-rec.c \
	-framework AudioToolbox -framework CoreAudio -framework CoreFoundation
cp Info.plist $A/
codesign -f -s - dist/XnuSoundLoop.app
echo "built dist/XnuSoundLoop.app"
