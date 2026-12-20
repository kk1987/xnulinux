# xnu-bt: the host's Bluetooth controller in the hosted macOS

The hosted macOS gets the Linux host's Bluetooth controller (on the HP OmniBook X 14, the MediaTek MT7925's) as a USB
Bluetooth dongle, and drives it with its own Bluetooth stack: pairing, AirPods and other audio, keyboards and mice, and
the LE advertising and scanning of Continuity. While macOS has it, Linux has no Bluetooth; it gets the controller back
when the hosted system stops.

```
controller (btusb) ← HCI_CHANNEL_USER ← xnu-bt-usbip (host, 192.168.77.1:3242)
                                             │ USB/IP over xnu0
macOS: org.xnulinux.bt-usbip (usbci-host + libsingusbip) → AppleUSBUserHCI → "ASUS USB-BT500" → bluetoothd
```

| Path | What it is |
|---|---|
| `main.go` | `xnu-bt-usbip`, the host side (Go, no dependencies) |
| `xnu-bt-usbip.service` | its systemd unit, started and stopped with `xnulinux.service` |
| `org.xnulinux.bt-usbip.plist` | the guest's LaunchDaemon that imports the controller |
| `xnu-bt-input-guard.m`, `org.xnulinux.bt-input-guard.plist` | a guest agent that keeps the default input off Bluetooth headsets (Limits) |
| `btusb-user-sco.patch` | Linux `btusb` patch so SCO links on `HCI_CHANNEL_USER` switch the USB isochronous altsetting |
| `xnu-patches/0042-linux64-bluetoothd-usb-ble-adv.patch` | bluetoothd's patches for a third-party controller |

## How it works

- `xnu-bt-usbip` takes the controller from Linux through a raw HCI user channel (BlueZ lets go of it) and serves it over
  USB/IP as an ASUS USB-BT500 (`0b05:190e`), one of the USB dongles that macOS's `bluetoothd` drives itself through
  `AppleUSBHostInterfaceUserClient` (macOS has no kernel Bluetooth transport since 12). HCI commands come as class
  requests on endpoint 0, events go out on the interrupt endpoint, ACL data both ways on the bulk endpoints, and SCO
  voice both ways on isochronous endpoints `0x03` / `0x83`.
- For SCO voice (headset microphone and HFP calls), three pieces work together: Linux's `btusb` needs
  `btusb-user-sco.patch` to follow SCO links on `HCI_CHANNEL_USER` and switch the controller's isochronous alternate
  setting; `xnu-bt-usbip` bridges HCI SCO packets to the USB/IP isochronous endpoints on a 1 ms frame clock; and
  `xnu.ko` patches `AppleUSBUserHCIRequest::update` at load time so `AppleUSBUserHCI` updates `_bytesTransferred` and
  mirrors `_transactionList` into the legacy `IOUSBHostIsochronousFrame` list for `ReadIsochPipeAsync`.
- In the guest, the USB/IP client of the USB passthrough (`usbci-host` with `libsingusbip.dylib`, on
  `AppleUSBUserHCI`) imports it, and imports it again whenever the host side comes back.
- `bluetoothd` takes the dongle for a `THIRD_PARTY_DONGLE`. For that chipset it wants the internal controller's info in
  NVRAM and turns off LE extended advertising, scanning and connecting; patch 0042 changes that in memory, in macOS
  27.3's (26C62) arm64e `bluetoothd` only (see the patch).
- One difference from Apple's controllers is worked around on the host: `bluetoothd` sets an advertising set's random
  address before it creates the set, which a Bluetooth 5 controller refuses. `xnu-bt-usbip` answers that command itself
  and sends it once the set exists.
- The user channel stays open while the guest restarts. If it fails (Linux reset or removed the controller),
  `xnu-bt-usbip` exits and systemd starts it again.

## Install

On the Linux host:

```sh
go -C tools/hosted/xnu-bt build -o /tmp/xnu-bt-usbip . && sudo install -m 755 /tmp/xnu-bt-usbip /usr/local/bin/
sudo install -m 644 tools/hosted/xnu-bt/xnu-bt-usbip.service /etc/systemd/system/
sudo systemctl daemon-reload && sudo systemctl enable xnu-bt-usbip && sudo systemctl start xnu-bt-usbip
```

`BOOTARGS` in `/etc/xnulinux.conf` need `bt-transport-override=0` (in place of the default's `=10`, with which
`bluetoothd` doesn't look for a USB controller) and `AppleUSBUserHCI-isoch=1` (without it `AppleUSBUserHCI` refuses
isochronous endpoints, and `bluetoothd` gives up on the dongle when it finds no SCO interface):

```sh
BOOTARGS="amfi_get_out_of_my_way=1 lp-sip0=2050 bt-transport-override=0 AppleUSBUserHCI-isoch=1"
```

and the collection needs patch 0042 (`scripts/build-slot.sh`).

In the guest, which needs the USB passthrough's client (`/usr/local/libexec/usbci-host` and
`/usr/local/lib/libsingusbip.dylib`), as root:

```sh
install -m 644 -o root -g wheel org.xnulinux.bt-usbip.plist /Library/LaunchDaemons/
launchctl bootstrap system /Library/LaunchDaemons/org.xnulinux.bt-usbip.plist
launchctl enable system/com.apple.bluetoothd                   # mk-macvm-disk.sh disables it
launchctl bootout system/org.xnulinux.btaudio-stub; launchctl disable system/org.xnulinux.btaudio-stub
mkdir -p /etc/bluetool && touch /etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate /etc/bluetool/SkipBluetoothFirmwareBoot
```

`xnu-btaudio-stub` (tools/hosted/xnu-sound) stands in for `bluetoothd`'s `com.apple.BTAudioHALPlugin.xpc` when
`bluetoothd` is off; with Bluetooth on, `bluetoothd` has that service itself. The two `/etc/bluetool` files keep
`BlueTool` from trying to load Apple firmware into the controller; they were set while this was brought up, and whether
`bluetoothd` still needs them was not checked.

And, since the MT7925 doesn't transmit HCI SCO voice (Limits), the input guard, in the guest as root:

```sh
clang -O2 -fobjc-arc -framework Foundation -framework CoreAudio -o /tmp/xnu-bt-input-guard xnu-bt-input-guard.m
install -m 755 -o root -g wheel /tmp/xnu-bt-input-guard /usr/local/bin/
install -m 644 -o root -g wheel org.xnulinux.bt-input-guard.plist /Library/LaunchAgents/
launchctl bootstrap gui/$(id -u <user>) /Library/LaunchAgents/org.xnulinux.bt-input-guard.plist
```

Check: `system_profiler SPBluetoothDataType` shows `State: On`, `Chipset: THIRD_PARTY_DONGLE` and the host
controller's address; `journalctl -u xnu-bt-usbip` on the host shows `guest attached`. `-v` logs every HCI command.

## Limits

- SCO voice over `HCI_CHANNEL_USER` requires the host kernel's `btusb` module to be built with `btusb-user-sco.patch`
  (e.g. via DKMS); without it, stock `btusb` leaves the controller's isochronous interface at altsetting 0 and no SCO
  packets cross the USB bus. The patch is against `btusb_main.c` of 7.3.8; a DKMS package of it should be pinned to
  that kernel (`BUILD_EXCLUSIVE_KERNEL`) rather than rebuilt from the same source for a newer one.
- In calls (HFP), the headset's microphone works but nothing plays in the headset. The voice does reach the MT7925:
  correct handle, 48-byte packets on altsetting 2, the guest's audio inside. The controller doesn't put it on the
  air. Linux's own BlueZ and PipeWire on the same machine get the same silence with CVSD and with mSBC, so it is the
  controller (or its firmware), not this bridge. With SCO flow control on, the MT7925 reports no completed SCO
  packets at all.
  macOS makes a headset the default input when it connects, and System Settings > Sound > Input opens the default
  input for its level meter, so just opening that pane would cut the headset's sound. `xnu-bt-input-guard` puts the
  default input back on the previous (non-Bluetooth) one whenever it becomes a Bluetooth device, so the headset stays
  on A2DP; an app that opens the headset's microphone by name still switches it to HFP.
- The `bluetoothd` patch matches one `bluetoothd`, the arm64e slice of 27.3 (26C62). On another macOS build `bluetoothd`
  runs unpatched, and Bluetooth fails as it did before.
- AirPods connect on their own when worn, but don't switch between devices of the same Apple Account: they pair as
  a local pairing (`CloudPaired: No` in `wdutil info`), not through the iCloud pairing record.
- `bluetoothd` sends a vendor command (`0xfd3c`) that the MT7925 fails with status 1; nothing seen depends on it.
