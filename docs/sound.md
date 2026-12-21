# Sound

The hosted macOS has speakers and a microphone of its own, "xnulinux Speakers" and "xnulinux Microphone", and a
process on the Linux host plays and records them through PipeWire, through memory the two share. No packet and no
kernel is between them.

- `kexts/XnuShm` keeps 64 KiB of wired memory and publishes it to the host (`linux64_shm_publish`); fki has it at
  `/dev/xnu-shm` (`fki-ko/fki.h`). In the hosted system only root and coreaudiod's user can map it.
- `tools/hosted/xnu-sound/XnuAudio.c` is the devices: an AudioServerPlugIn with two devices, stereo, 48 kHz, each with a
  volume and a mute control. What coreaudiod mixes for the speakers goes as 16-bit frames into a ring of 12288 frames
  (256 ms) in that memory; what the microphone gives comes from a second ring of 3072 frames (`xnu-sound.h`).
- `tools/hosted/xnu-sound/xnu-sound-sink` maps the same memory on the host and connects both rings to the default
  PipeWire sink and source, as a user unit.
- `tools/hosted/xnu-sound/xnu-sound-play` is the plain player: the speakers' frames on its standard output, for any
  program that plays raw frames. It is not needed with the sink.
- `tools/hosted/xnu-audio` is the earlier version over UDP, kept to compare: its devices are named "(UDP)", it installs
  next to this one, and choosing a device in macOS switches between the two (its README).

## Setting it up

In the hosted system (with its command line developer tools), or on the Mac before `scripts/mk-macvm-disk.sh`, build
the parts into `tools/hosted/xnu-sound/dist`:

    tools/hosted/xnu-sound/build-darwin.sh

`mk-macvm-disk.sh` installs them (`AUDIO=` names another directory) and leaves coreaudiod and audiomxd enabled; without
them both stay disabled and the hosted system has no sound device. In a running hosted system:

    sudo cp -R tools/hosted/xnu-sound/dist/XnuAudio.driver /Library/Audio/Plug-Ins/HAL/
    sudo launchctl kickstart -k system/com.apple.audio.coreaudiod

On the host, as the user whose PipeWire plays it, with `/dev/xnu-shm` given to the user at the seat:

    sudo install -m 644 tools/hosted/xnu-sound/70-xnu-shm.rules /etc/udev/rules.d/ && sudo udevadm control --reload
    make -C tools/hosted/xnu-sound
    install -D tools/hosted/xnu-sound/xnu-sound-sink ~/.local/bin/xnu-sound-sink
    install -D -m 644 tools/hosted/xnu-sound/xnu-sound-sink.service ~/.config/systemd/user/xnu-sound-sink.service
    systemctl --user daemon-reload && systemctl --user enable --now xnu-sound-sink

The sink waits for `/dev/xnu-shm` and for the devices, and again after each stop of the hosted system. `-v` (the unit
has it) logs a line for each second with a stall, an underrun or a drop (`journalctl --user -u xnu-sound-sink`).

Without the sink, the speakers alone play through the plain player:

    make -C tools/hosted/xnu-sound
    sudo tools/hosted/xnu-sound/xnu-sound-play |
        pw-cat --playback --format=s16 --rate=48000 --channels=2 --latency=20ms -

## How it keeps time

- **Ahead of time.** The devices' clock is the hosted system's `mach_absolute_time` at the nominal rate. coreaudiod
  mixes ahead of it, and some clients far ahead: Safari's IO cycles are 4096 frames (85 ms), mixed at once. The device
  writes them as they come and says in `lead` how many were not due yet, and the sink keeps its queue 30 ms behind
  the frame that is due, not behind the last written.
- **Where the device is.** The two sides share no time stamps, but the device's clock and the host's
  `CLOCK_MONOTONIC_RAW` are the same counter. The sink sees the device's counters (`written`, `mic_read`) step once
  an IO cycle of the device's, at its own next process call, up to a quantum (10 ms) late; it draws the line through
  the earliest-looking sightings and takes the device's position from that. Taken from the counters as they were
  seen, the DLLs' error jumped by up to a quantum each call, which at their gain (3 ppm a frame) swung the rate from
  one 500 ppm limit to the other: 150 ppm of flutter and a latency that wandered 8 ms (`test/loopback.py`).
- **Drift.** The hosted system's clock is the CPU counter and PipeWire's is the sound card's crystal. The sink trims
  PipeWire's adaptive resampler with a DLL, as PipeWire's RTP receiver does, at the DLL's low bandwidth and within
  500 ppm: at `SPA_DLL_BW_MAX` a few milliseconds of jitter came out as pitch swings of 0.2 to 0.5 %. A stall of the
  graph that piles up more than 15 ms over the target is dropped back to it at once. Recording goes the same way the
  other direction: the device reads 20 ms behind the host's last frame, and the sink keeps that distance where it was
  on average in the second after the device's first (its start is not steady) by trimming the capture resampler, so
  the device neither runs dry nor skips. The recording ring holds 64 ms, less than a client's IO cycle can read at
  once (4096 frames, 85 ms), so while something records the device copies it every 2 ms into a buffer of its own and
  reads from that. A DLL at its limit stops integrating: one that went on held the recording
  3 ms off for a minute and a half.
- **Realtime.** The sink's process callbacks run in PipeWire's data thread, which needs realtime scheduling (rtkit)
  to keep their deadline while the hosted system keeps the CPUs busy: without it every stall of 19 to 24 ms between
  cycles was a click.
- **Latency.** Once a second the sink writes what it measures, PipeWire's and the sound card's delay
  (`pw_stream_get_time_n()`) plus its own queue, both ways; the devices report it as `kAudioDevicePropertyLatency`
  (with 5 ms of hysteresis), so players keep picture and sound together on speakers, headphones or Bluetooth.

## Microphone

The sink's capture stream ("macOS (xnulinux) Mic") is inactive (`PW_STREAM_FLAG_INACTIVE`: no microphone in use on the
host) until something in the hosted system records. The device then sets `mic_on` and counts `mic_beat` every 100 ms;
the sink starts within 50 ms, and stops when `mic_on` goes back to 0, or 2.5 s after the beat stopped (coreaudiod died).

## Volume and mute

Both ways between the devices and the host's default sink and source (WirePlumber's `"default"` metadata; the active
device's Route, or the node's Props), on the same cubic curve PipeWire's tools and KDE show (linear = scalar³). Each
side writes its level into one word with a count of its changes (`guest_out`, `guest_in`, `host_out`, `host_in`), and
the other applies what changed. While the sink reports a level the devices pass their frames at unity gain (0 when
muted), so the volume is applied once, on the host; when it stops reporting (no sink, its beat stopped for 1 s, or no
default device) the devices attenuate themselves again. The level a side set itself in the last 0.4-0.5 s wins over the
other's, which may be the older steps of a slider drag on their way back. For 1.5 s after coreaudiod starts, the levels
it restores from its own settings are not sent: the host's replace them.

## coreaudiod and Bluetooth

`mk-macvm-disk.sh` disables bluetoothd (there is no Bluetooth controller). coreaudiod's own BTAudioHALPlugin then
retries its connection to bluetoothd's `com.apple.BTAudioHALPlugin.xpc` in a tight loop, at about a quarter of a CPU.
`xnu-btaudio-stub` (`org.xnulinux.btaudio-stub.plist`) takes that name and accepts connections without answering, which
is all the plug-in needs to stop retrying.

## Measuring it

`tools/hosted/xnu-sound/test/loopback.py` measures the whole loop, for this sink and for the UDP one in
`tools/hosted/xnu-audio`. It links the sink's playback stream to its own capture stream in place of the host's
microphone, so what macOS plays on "xnulinux Speakers" comes back on "xnulinux Microphone", and runs
`XnuSoundLoop.app` (`test/xnu-sound-loop-rec.c`; `test/xnu-sound-loop.c` analyzes what it recorded) in macOS, which plays and records at once:

- a 1 kHz sine on the left: its phase every 10 ms gives wow and flutter, the pitch error and glitches (a step of the
  phase, or the level dropping);
- white noise on the right, a function of the frame's number: cross-correlating each 50 ms of the recording with it
  finds which frame came back, which gives the round-trip latency by macOS's time stamps, its jitter and drift, and
  jumps of whole periods of the sine that its phase does not see.

The script adds what the sink counted (underruns, drops, resets, its rate correction) and puts the links back. The
host's volume is held at 30 % or below while it runs, because the loop still plays on the host's speakers.

    tools/hosted/xnu-sound/test/loopback.py                 # both, 60 s each
    tools/hosted/xnu-sound/test/loopback.py -s shm -t 300 -b 512 -b 4096

Once, in macOS: `tools/hosted/xnu-sound/test/build-darwin.sh`, copy `dist/XnuSoundLoop.app` to `~/Applications`, and
allow it the microphone when macOS asks on its first run. macOS never lets a program started over ssh record: it
gets silence.

## What it does not do

- 48 kHz only (coreaudiod converts other rates), 16-bit in the rings.
- An EL0 host has no `/dev/xnu-shm` publication (`fki_shm_publish` refuses memory it cannot map).
- If the sink is killed as soon as it gets realtime priority: libpipewire-module-rt asks the desktop portal through
  the session bus, and a portal that answers `RTTimeUSecMax` 0 sets `RLIMIT_RTTIME` to 0. A drop-in with
  `Environment=DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent` makes it ask the system rtkit instead.
