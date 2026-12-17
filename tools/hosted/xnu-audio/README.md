# xnu-audio: the hosted macOS's sound over UDP, for comparison

The first version of the hosted system's sound, kept to compare with the one in `tools/hosted/xnu-sound`
([docs/sound.md](../../../docs/sound.md)), which goes through shared memory instead. The two are installed side by side:

- **"xnulinux Speakers (UDP)"** and **"xnulinux Microphone (UDP)"** come from this plug-in, `XnuAudioUDP.driver`, and
  play and record through `xnu-audio-sink` over UDP;
- **"xnulinux Speakers"** and **"xnulinux Microphone"** come from `XnuAudio.driver` and `xnu-sound-sink`.

Choosing a device in macOS (System Settings > Sound, or the menu bar) switches between them while things play. Both
sinks run at once; each one's PipeWire streams are inactive while its devices are not in use, and both follow the
host's default sink and source for volume and mute.

```
Playback:  apps → coreaudiod → XnuAudioUDP.driver → XAU1 UDP → 192.168.77.1:47130 → xnu-audio-sink → PipeWire sink
Capture:   PipeWire source → xnu-audio-sink → XAM1 UDP (on XAC1 start/keepalive) → XnuAudioUDP.driver → coreaudiod → apps
Telemetry: xnu-audio-sink (pw_stream_get_time_n) → XAL1 UDP → XnuAudioUDP.driver (dynamic kAudioDevicePropertyLatency)
Controls:  PipeWire default sink/source (Route/Props) ↔ XAV1 UDP ↔ XnuAudioUDP.driver (volume, speaker mute, mic mute)
```

| File | What it is |
|---|---|
| `XnuAudio.c`, `Info.plist` | the AudioServerPlugIn, arm64e (coreaudiod's driver service loads no other slice) |
| `build-darwin.sh` | builds `dist/XnuAudioUDP.driver` (on macOS) |
| `xnu-audio-sink.c`, `xnu-audio-sink.service` | the host side: PipeWire playback + on-demand capture + latency telemetry, as a systemd user unit |

## Install

In the hosted system, next to `XnuAudio.driver` (which `scripts/mk-macvm-disk.sh` installs, with `xnu-btaudio-stub`):

```sh
tools/hosted/xnu-audio/build-darwin.sh
sudo cp -R tools/hosted/xnu-audio/dist/XnuAudioUDP.driver /Library/Audio/Plug-Ins/HAL/
sudo launchctl kickstart -k system/com.apple.audio.coreaudiod
```

On the Linux host, as the user whose desktop session plays it:

```sh
cc -O2 -Wall -o ~/.local/bin/xnu-audio-sink tools/hosted/xnu-audio/xnu-audio-sink.c \
    $(pkg-config --cflags --libs libpipewire-0.3) -lm
install -D -m 644 tools/hosted/xnu-audio/xnu-audio-sink.service ~/.config/systemd/user/xnu-audio-sink.service
systemctl --user daemon-reload && systemctl --user enable --now xnu-audio-sink
```

The sink binds 192.168.77.1 with `IP_FREEBIND`, so it can run before `xnulinux.service` brings the link up. `-v` logs
a line for each second with a stall, a lost datagram, an underrun or a drop (`journalctl --user -u xnu-audio-sink`).

## How it keeps time

- **The plug-in sends each frame when it is due.** An IO cycle can be large and early: Safari's are 4096 frames
  (85 ms), mixed well ahead of time. Sent as they come, they reach the host in bursts, and a queue that bridges them
  is 85 ms or more. The device's clock is `mach_absolute_time` at the nominal rate, so the plug-in knows when each
  sample is due; its sender thread wakes every 5 ms and sends what has come due.
- **Datagrams are numbered.** When coreaudiod's IO thread wakes late, the HAL moves the next cycle's sample time on,
  with nothing missing from the sound. The sink plays datagrams that follow each other back to back whatever their
  sample times say, and fills with silence only where datagrams were lost.
- **Drift.** The hosted system's clock is the CPU counter and PipeWire's is the sound card's crystal. The sink keeps
  30 ms queued, trimming PipeWire's adaptive resampler with a DLL as PipeWire's RTP receiver does, at the DLL's low
  bandwidth and within 500 ppm: at `SPA_DLL_BW_MAX` the queue's few milliseconds of jitter came out as pitch swings of
  0.2 to 0.5 %. A stall of the graph that piles up more than 15 ms over the target is dropped back to it at once, so
  the sound stays where the device's reported latency (50 ms) says it is.
- **Realtime.** The sink's process callbacks run in PipeWire's data thread, which needs realtime scheduling (rtkit)
  to keep their deadline while the hosted system keeps the CPUs busy: on a host without rtkit, both PipeWire's own data
  thread and the sink's ran `SCHED_OTHER`, and every stall of 19 to 24 ms between cycles was a click.
- **Real-time A/V sync latency calibration.** The sink reads live PipeWire + hardware delay via `pw_stream_get_time_n()`
  on both playback and capture streams, adds the EMA-smoothed ring queue depth, and sends `XAL1` telemetry packets back to
  `XnuAudio.driver` on stream activation and at 1 Hz. The plug-in snaps immediately on the first measurement and then
  updates `kAudioDevicePropertyLatency` with a 5 ms (240-frame) hysteresis deadband, firing `PropertiesChanged` so
  AVFoundation, Safari and QuickTime stay in sync across internal speakers, wired headphones and Bluetooth outputs.
- **On-demand microphone capture.** The host creates a second PipeWire input stream (`macOS (xnulinux) Mic`) with
  `PW_STREAM_FLAG_INACTIVE` so no microphone indicator or DSP wakeup occurs when idle. When a macOS client starts input
  IO, `XnuAudio.driver` sends `XAC1` start/keepalive datagrams (every 500 ms) and receives 5 ms (240-frame) `XAM1` s16le
  datagrams into a bounded-latency SPSC ring (20 ms target, 50 ms cap). Stopping input IO sends `XAC1` stop immediately
  (with a 2.5 s timeout fallback if the guest crashes).
- **Bidirectional volume & mute sync (`XAV1`).** `xnu-audio-sink` shares a single `pw_core` and watches WirePlumber's
  `"default"` metadata (`default.audio.sink` / `default.audio.source`) plus the active device's `SPA_PARAM_Route` and
  node's `SPA_PARAM_Props`. `XnuAudio.driver` keeps a zero-CPU `poll()` control thread active even when idle so speaker
  volume, speaker mute, microphone volume and microphone mute stay synchronized in both directions (matching PipeWire's
  cubic UI taper `linear = scalar^3`). While host sync is active, `XnuAudio.driver` runs playback and capture at unity
  gain (0 on mute) so PipeWire applies the synchronized volume once without double attenuation; a 1.5 s startup guard
  prevents `coreaudiod`'s persisted `DeviceSettings.plist` from overwriting host speaker volume on boot/restart. Each
  direction counts as synced only while the sink reports it: after 15 s without (the sink stopped, is an older build,
  or the host has no default sink or source) the plug-in attenuates locally again, from the last synced level.

## Measuring it

Play a sine in the hosted system and record what PipeWire plays:

```sh
pw-record --target <the sink's node> -P stream.capture.sink=true --rate 48000 --channels 2 --format s16 out.wav
```

Demodulated at the tone's frequency in 10 ms blocks, a jump of the phase is a click and a change of its slope a
change of pitch. On an HP OmniBook X 14 (macOS 27.2, PipeWire 1.6, rtkit): four runs of 50 to 55 s each, with afplay
and with Safari, had no click; the pitch stayed within about 520 ppm.

## Limits

- 48 kHz only (other rates are converted by coreaudiod), 16-bit on the link.
- The link is the hosted Ethernet's; the sink trusts any datagram that reaches its address and port.
- If the sink is killed as soon as it gets realtime priority: libpipewire-module-rt asks the desktop portal through
  the session bus, and a portal that answers `RTTimeUSecMax` 0 sets `RLIMIT_RTTIME` to 0. A drop-in with
  `Environment=DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent` makes it ask the system rtkit instead.
