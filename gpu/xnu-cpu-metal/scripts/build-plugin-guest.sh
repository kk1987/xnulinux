#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# In the guest: the plug-in for arm64 and arm64e against a libxnu_m2v.dylib of both, and with --install both into
# /Library/GPUBundles/XnuCpuMetal.bundle (as root; what was there is kept in /var/root/metal-<label>).
# build-plugin-guest.sh TREE [--install LABEL]: TREE has src/ (this one) and out/libxnu_m2v.dylib.
set -euo pipefail
R=$1; O=$R/out; B=/Library/GPUBundles/XnuCpuMetal.bundle; SDK=$(xcrun --show-sdk-path)
if [ "${2:-}" != --install ]; then
  rm -f "$O/XnuCpuMetal" "$O/XnuCpuMetal.arm64" "$O/XnuCpuMetal.arm64e"   # an earlier run as root left files this one cannot write
  for a in arm64 arm64e; do
    clang++ -arch $a -bundle -O2 -Wno-deprecated-declarations -std=c++20 -fobjc-arc -isysroot "$SDK" -F"$SDK/System/Library/PrivateFrameworks" \
      -I"$R/src/xnu-m2v-bridge/include" -I"$R/src/xnu-cpu-metal-bundle" "$R/src/xnu-cpu-metal-bundle/XnuCpuMetalPlugin.mm" \
      -L"$O" -lxnu_m2v -Wl,-rpath,@loader_path/../Frameworks -framework Foundation -framework Metal -framework IOKit \
      -framework IOSurface -framework IOGPU -o "$O/XnuCpuMetal.$a" &
    pids="${pids:-} $!"
  done
  for p in $pids; do wait "$p"; done
  lipo -create "$O/XnuCpuMetal.arm64" "$O/XnuCpuMetal.arm64e" -output "$O/XnuCpuMetal"
  codesign -s - --force "$O/XnuCpuMetal"; lipo -info "$O/XnuCpuMetal"
  exit 0
fi
K=/var/root/metal-$3
[ ! -e "$K" ] || { echo "$K is there already" >&2; exit 1; }
cp -R "$B" "$K"
# Moved into place: the running processes keep the files they have mapped
for f in "Frameworks/libxnu_m2v.dylib" "MacOS/XnuCpuMetal"; do
  cp "$O/$(basename "$f")" "$B/Contents/$f.new"; mv -f "$B/Contents/$f.new" "$B/Contents/$f"
done
codesign -s - --force "$B"; echo "installed; the old one is in $K"
