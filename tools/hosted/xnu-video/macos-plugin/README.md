# XnuVideoService.bundle (`VTDecoderXPCService` Plugin)

Provides out-of-process hardware decode (`H.264`, `HEVC`, `VP9`, `AV1`) inside `VTDecoderXPCService` for sandboxed macOS clients (e.g. Firefox or App Sandbox apps) that cannot directly open `AppleVideoToolboxParavirtualizationUserClient`, without unsealing the APFS root filesystem.

## Build (on macOS guest)

```sh
# 1. Build universal (arm64 + arm64e) plugin bundle
clang++ -std=c++17 -O2 -arch arm64 -arch arm64e -bundle \
  -framework CoreFoundation -framework CoreMedia -framework VideoToolbox \
  XnuVideoService.cpp -o XnuVideoService

mkdir -p /Library/Video/Plug-Ins/XnuVideoService.bundle/Contents/MacOS
cp XnuVideoService /Library/Video/Plug-Ins/XnuVideoService.bundle/Contents/MacOS/
cp Info.plist /Library/Video/Plug-Ins/XnuVideoService.bundle/Contents/
codesign -f -s - /Library/Video/Plug-Ins/XnuVideoService.bundle

# 2. Build and install read-only bindfs union mount helper
clang -O2 -arch arm64e xnu-video-mount.c -o /usr/local/libexec/xnu-video-mount
codesign -f -s - --entitlements entitlements.plist /usr/local/libexec/xnu-video-mount
cp org.xnulinux.video-mount.plist /Library/LaunchDaemons/
```

## Trust Cache (on Linux host)

Add the CDHashes of both slices of `XnuVideoService` (`codesign -dvvv --arch=arm64` / `arm64e`) and `/usr/local/libexec/xnu-video-mount` to `/lib/firmware/xnu/slots/B/trustcache.bin` using `scripts/add-trustcache.py`. On next boot, `org.xnulinux.video-mount` overlays `/Library/Video/Plug-Ins` read-only (`MNT_RDONLY | MNT_UNION`) onto `/System/Library/Video/Plug-Ins`, keeping `/` 100% APFS SSV sealed.
