<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Parallels Desktop's virtual machines in the hosted macOS

There is no EL2 for Hypervisor.framework here. Parallels Desktop runs its machines when a library in its VM process
(`prl_vm_app`) carries the framework's calls to the host's KVM; that bridge is not part of this repository.

A virtual machine then needs one setting: `devices.gic.hv_support=1` in its system flags has Parallels use the framework's
interrupt controller, which the bridge backs with KVM's. Parallels emulates its own by default, and KVM does not give it
the guest's accesses to it: the machine stops in its firmware (`ArmGicDxe.dll`, `gic version=3 (emulated)` in the
machine's `parallels.log`).

`xnu-bless-pvm` gives the setting, and 3D acceleration along with it, to each registered machine of the user that lacks
the flag. Other flags are kept, and a machine that has the flag is not touched again. `--check` changes nothing.
`xnulinux.bless-pvm.plist` runs it when Parallels' list of machines changes. In the guest, as root:

    install -m 755 xnu-bless-pvm /usr/local/bin/
    install -m 644 xnulinux.bless-pvm.plist /Library/LaunchAgents/
    launchctl bootstrap gui/501 /Library/LaunchAgents/xnulinux.bless-pvm.plist    # 501: the logged-in user

A new machine has its settings within a second. One started before that stops in its firmware once and runs the next time.
What was changed is in `/tmp/xnu-bless-pvm.log`. The script needs `python3` (Xcode's command line tools).
