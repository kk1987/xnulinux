#!/bin/bash
# Runs inside the guest (init.c starts it): the tree named on the kernel's command line, the command given there.
tree=$(sed -n 's/.*fkivm\.tree=\([^ ]*\).*/\1/p' /proc/cmdline)
cmd=$(sed -n 's/.*fkivm\.cmd=\([^ ]*\).*/\1/p' /proc/cmdline | tr , ' ')
T=/work/$tree
echo "### guest $(uname -r), $(nproc) CPUs, tree $tree: $cmd"
ip link set lo up
dmesg -n 1
cd /tmp
case $cmd in
all) set -- iface hostcall vmcheck;;
*) set -- $cmd;;
esac
rc=0
while [ $# -gt 0 ]; do
  what=$1; shift
  case $what in
  iface)  # the rest of the words up to the next suite name are its groups
    g=; while [ $# -gt 0 ] && ! [[ $1 =~ ^(iface|hostcall|vmcheck|sh)$ ]]; do g="$g $1"; shift; done
    echo "### iface$g"; bash "$T/fki-ko/test/iface/run.sh" $g; r=$?;;
  hostcall)
    g=; while [ $# -gt 0 ] && ! [[ $1 =~ ^(iface|hostcall|vmcheck|sh)$ ]]; do g="$g $1"; shift; done
    echo "### hostcall$g"; insmod "$T/fki-ko/fki.ko" && bash "$T/fki-ko/test/hostcall/run.sh" $g; r=$?; rmmod fki;;
  vmcheck)
    g=; while [ $# -gt 0 ] && ! [[ $1 =~ ^(iface|hostcall|vmcheck|sh)$ ]]; do g="$g $1"; shift; done
    echo "### vmcheck$g"; bash "$T/fki-ko/test/vm/checks.sh" $g; r=$?;;
  sh) echo "### sh $*"; eval "$*"; r=$?; set --;;
  *) echo "no such suite $what"; r=2;;
  esac
  echo "### $what: exit $r"
  [ $r = 0 ] || rc=1
done
dmesg | grep -E 'WARNING|BUG|Oops|Call trace|refcount|Unable to handle' | head -20 | sed 's/^/### kernel: /'
exit $rc
