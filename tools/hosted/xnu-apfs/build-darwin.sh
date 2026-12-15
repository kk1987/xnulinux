#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# On macOS (Xcode or the command line tools): dist/xnu-apfs, installed at /usr/local/libexec/xnu-apfs of the hosted
# system. Prints the cdhash to add to /etc/xnulinux/local-cdhashes.txt on the host (xnu-apfs.c says why).
set -euo pipefail
cd "$(dirname "$0")"
rm -rf dist; mkdir -p dist
xcrun clang -arch arm64e -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror -o dist/xnu-apfs xnu-apfs.c \
	-framework CoreFoundation -F/System/Library/PrivateFrameworks -framework APFS
codesign -f -s - -i org.xnulinux.apfs --entitlements entitlements.plist dist/xnu-apfs
codesign -dvvv dist/xnu-apfs 2>&1 | sed -n 's/^CDHash=//p'
