#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# fki's tests in a throw-away KVM guest that boots the host's own kernel image, so a host that is running a hosted
# system on fki.ko is never touched: nothing is loaded into the host's kernel, no host device node is opened. The
# guest sees two host directories over 9p: /usr (read-only, under a tmpfs overlay) and a work directory (WORK) that
# holds a copy of each fki-ko tree under test, built here with the host's compiler and headers.
#   run.sh [TREE=PATH...] [-- GUEST-COMMAND]
# TREE=PATH: a directory holding fki-ko/ (several may be given, each gets its own guest boot); the default is
# new=<this checkout>. GUEST-COMMAND runs in each guest with $T the tree's copy (default: all, see guest.sh).
# Example: run.sh old=/path/to/6573703 new=/path/to/agy-fix
#          run.sh old=... new=... -- iface enter clock
# Prints each guest's console; exit status 0 when every guest said 0.
set -u
D=$(cd "$(dirname "$0")" && pwd)
K=${KERNEL_IMAGE:-/boot/vmlinuz-linux-omarchy}
KD=${KDIR:-/lib/modules/$(uname -r)/build}
M=/lib/modules/$(uname -r)/kernel
WORK=${WORK:-/tmp/fkivm-$(id -un)}
SMP=${SMP:-4}  # also MEM (MiB), TMO (s), APPEND (more of the guest kernel command line)
SMP=${SMP:-4}; MEM=${MEM:-4096}; TMO=${TMO:-1500}
trees=(); cmd=all
while [ $# -gt 0 ]; do case $1 in --) shift; cmd="$*"; break;; *=*) trees+=("$1"); shift;; *) echo "bad argument $1" >&2; exit 2;; esac; done
[ ${#trees[@]} -gt 0 ] || trees=("new=$(cd "$D/../../.." && pwd)")
mkdir -p "$WORK/initrd/m" "$WORK/initrd/r"
for d in dev proc sys; do mkdir -p "$WORK/initrd/$d"; done
cc -static -O2 -Wall -o "$WORK/initrd/init" "$D/init.c" || exit 2
for m in fs/netfs/netfs net/9p/9pnet net/9p/9pnet_virtio fs/9p/9p fs/overlayfs/overlay; do
  zstd -qdf "$M/$m.ko.zst" -o "$WORK/initrd/m/${m##*/}.ko" || exit 2
done
(cd "$WORK/initrd" && find . | cpio -o -H newc --quiet) > "$WORK/initramfs.cpio" || exit 2
cp "$D/guest.sh" "$WORK/guest.sh"
rc=0
for tv in "${trees[@]}"; do
  name=${tv%%=*}; src=${tv#*=}
  T=$WORK/$name; rm -rf "$T"; mkdir -p "$T"
  cp -r "$src/fki-ko" "$T/" || exit 2
  # the vm tests ride along with every tree (an old tree has none of its own)
  mkdir -p "$T/fki-ko/test/vm"; cp "$D"/*.c "$D"/*.S "$D"/Makefile "$D"/*.sh "$T/fki-ko/test/vm/" 2>/dev/null
  rm -f "$T"/fki-ko/*.o "$T"/fki-ko/*.ko
  log=$(make -C "$KD" M="$T/fki-ko" W=1 modules 2>&1) || { echo "$log" | tail -20; echo "$name: fki.ko did not build" >&2; exit 2; }
  echo "$log" | grep -E 'warning:' | sed "s/^/[$name build] /"
  out=$T/console.log
  echo "### $name ($src): $cmd"
  timeout "$TMO" qemu-system-aarch64 -M virt -cpu host -enable-kvm -m "$MEM" -smp "$SMP" \
	-nographic -no-reboot -kernel "$K" -initrd "$WORK/initramfs.cpio" \
	-fsdev local,id=usr,path=/usr,security_model=none,readonly=on -device virtio-9p-pci,fsdev=usr,mount_tag=usr \
	-fsdev local,id=work,path="$WORK",security_model=none -device virtio-9p-pci,fsdev=work,mount_tag=work \
	-append "console=ttyAMA0 rdinit=/init panic=-1 cma=128M loglevel=4 ${APPEND:-} fkivm.tree=$name fkivm.cmd=$(echo "$cmd" | tr ' ' ,)" \
	> "$out" 2>&1 < /dev/null
  q=$?
  tr -d '\r' < "$out" | sed -n '/^### guest/,$p'
  r=$(tr -d '\r' < "$out" | sed -n 's/^VM_EXIT=//p' | tail -1)
  [ -n "$r" ] || { echo "$name: the guest did not finish (qemu exit $q); the console's end:"; tr -d '\r' < "$out" | tail -40; r=3; }
  [ "$r" = 0 ] || rc=1
done
exit $rc
