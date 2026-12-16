# xnu-camera: the host's camera in the hosted macOS, on demand

The hosted macOS gets a camera, "xnulinux Camera", that shows the Linux host's camera. The host opens its camera only
while an app in macOS streams from this one, so the camera and its light stay off otherwise, and Linux apps can use the
camera whenever macOS doesn't. It is not USB passthrough: macOS doesn't drive the camera, it gets its frames.

```
host camera (V4L2, MJPEG) → xnu-camera-source → TCP 192.168.77.1:47133 → camera extension → CMIO → FaceTime, Zoom, ...
```

| Path | What it is |
|---|---|
| `source/` | `xnu-camera-source`, the host side (Go, no dependencies) |
| `xnu-camera-source.service` | its systemd user unit |
| `extension/main.swift` | the camera extension (CoreMediaIO `CMIOExtension`) |
| `app/main.swift` | `XnuCamera.app`, which installs the extension |
| `build-darwin.sh` | builds and signs `XnuCamera.app` into `dist/` (on macOS) |

## How it works

- When an app starts streaming, the extension connects to the host and asks for the size of the format the app chose
  (1280x720, 1920x1080 or 640x480, 30 fps). `xnu-camera-source` opens the camera at the nearest size it has, answers
  with that size, and sends the camera's own JPEG frames, one per message (protocol in `source/main.go`). The
  extension decodes each frame into the app's format.
- When the app stops, the extension closes the connection and the host closes the camera. A new connection replaces
  the one before, so a restarted extension gets the camera back at once.
- The host sends the newest frame and drops older unsent ones, so a guest that falls behind gets a lower frame rate,
  not a growing delay.
- Until the first frame arrives, or if the host sends none for a second (`xnu-camera-source` not running, the camera
  busy in a Linux app), the extension shows color bars and reconnects every 2 seconds.
- `xnu-camera-source` serves only the guest's address (`-allow`, default 192.168.77.77).

Decoding takes about 18 ms a frame at 1920x1080 in the guest (ImageIO into a BGRA buffer), so 1080p at 30 fps keeps
one CPU about half busy. The frames are drawn into an sRGB context. With a device RGB context, Core Graphics looked
for a display on every frame, which the extension doesn't have ("Invalid display 0x00000000"), decoding took 27 ms,
and FaceTime showed one frozen frame with color bars flickering over it; I didn't pin down which part of that caused
the picture.

A camera whose firmware lowers the frame rate in dim light (V4L2's `exposure_dynamic_framerate`) gives fewer than 30
frames a second; the HP 5MP camera gives about 20 indoors at night.

## Install

On the Linux host:

```sh
go -C tools/hosted/xnu-camera/source build -o ~/.local/bin/xnu-camera-source .
install -D -m 644 tools/hosted/xnu-camera/xnu-camera-source.service ~/.config/systemd/user/xnu-camera-source.service
systemctl --user daemon-reload && systemctl --user enable --now xnu-camera-source
```

`-device` picks another camera than `/dev/video0` (a `/dev/v4l/by-path/...-video-index0` name survives renumbering).

In the guest, build and sign the app (below), then:

```sh
sudo cp -R dist/XnuCamera.app /Applications/
open /Applications/XnuCamera.app
```

The first time, allow the extension in System Settings > General > Login Items & Extensions > Camera Extensions. The
app logs to `~/Library/Logs/XnuCamera.log`. `open /Applications/XnuCamera.app --args deactivate` removes it.

Opening a newer build replaces the installed extension without asking again. If an app was using the camera at that
moment, the camera disappears until CoreMediaIO registers the new one: the old process still held the service name,
so registering the new one failed ("Submit job failed ... Operation already in progress"). Then run
`sudo launchctl kickstart -k system/com.apple.cmio.registerassistantservice`, or restart. FaceTime captures through
`avconferenced`, which keeps the camera it found ("Camera not found for UID=…" afterwards, and FaceTime shows no
video): `killall avconferenced` too; it starts again when needed.

## Signing

macOS loads a system extension only when a developer team signed it, with a provisioning profile that allows it,
from an app in `/Applications`. A free Apple account can't make these profiles. With a paid one:

1. An Apple Development certificate whose private key is in the guest's keychain.
2. The guest registered as a Mac device: its Provisioning UDID is in `system_profiler SPHardwareDataType`.
3. Two bundle IDs, `BUNDLE_ID` and `BUNDLE_ID.extension`; the app's with the System Extension capability.
4. A macOS development profile for each, with that certificate and device.

Then `TEAM=... BUNDLE_ID=... SIGN_ID=... APP_PROFILE=... EXT_PROFILE=... ./build-darwin.sh`. The extension's
Mach service name and app group are `TEAM.BUNDLE_ID` (an app group prefixed with the team needs no registration).
Without `TEAM`, the script signs ad hoc, which only checks that the sources compile.
