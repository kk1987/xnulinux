#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# scripts/build-slot.sh: its arguments, and the vm-xnu-rebuild.sh run it makes on this host and in the build image.
# /etc/xnulinux.conf is $T/xnulinux.conf; vm-xnu-rebuild.sh and docker are stand-ins that note what they were given.
. "$(dirname "$0")/lib.sh"
sandbox_repo
P=$T/repo
sed "s|/etc/xnulinux.conf|$T/xnulinux.conf|g" "$REPO/scripts/build-slot.sh" > "$P/scripts/build-slot.sh"
cat > "$P/scripts/vm-xnu-rebuild.sh" <<EOF
echo "rebuild POC=\$POC KC_IN=\$KC_IN OUT_DIR=\$OUT_DIR AMFI_PLATFORM=\$AMFI_PLATFORM JOBS=\$JOBS SLOT_KC=\$SLOT_KC" >> "$T/calls"
EOF
stub docker <<'EOF'
case " $* " in *" sh -c "*) echo /home/builder;; esac
EOF
mkdir -p "$T/in" "$T/out/B"; echo kc > "$T/in/kernelcache.bin"
bs() { (cd "$T/in" && /bin/bash "$P/scripts/build-slot.sh" "$@") > "$T/out.txt" 2>&1; }

bs --kc kernelcache.bin --out ../out/B --amfi-platform 27 --jobs 3; s=$?
check 'on this host: vm-xnu-rebuild.sh with the kernelcache and slot directory as absolute paths, SLOT_KC=1' \
  [ $s = 0 -a "$(grep -c "^rebuild POC=$P KC_IN=$T/in/kernelcache.bin OUT_DIR=$T/out/B AMFI_PLATFORM=27 JOBS=3 SLOT_KC=1$" "$T/calls")" = 1 ]
check '... and no docker' not called '^docker '

: > "$T/calls"; printf 'BUILD_IMAGE=xnu-build\nBUILD_HOME=/srv/build-home\n' > "$T/xnulinux.conf"
bs --kc kernelcache.bin --out ../out/B --amfi-platform 27; s=$?
check 'with BUILD_IMAGE: the run is in that image, the build home at its $HOME and the repository at ~/w/poc' \
  eval '[ $s = 0 ] && called "^docker run --rm -v /srv/build-home:/home/builder -v $P:/home/builder/w/poc .*-e SLOT_KC=1 xnu-build bash /home/builder/w/poc/scripts/vm-xnu-rebuild.sh$"'
check '... the kernelcache read-only and the slot directory writable' \
  called "^docker run .* -v $T/in:/in-kc:ro -v $T/out/B:/out-slot .*-e KC_IN=/in-kc/kernelcache.bin -e OUT_DIR=/out-slot "
check '... and not on this host' not called '^rebuild '

printf 'BUILD_IMAGE=xnu-build\n' > "$T/xnulinux.conf"; bs --kc kernelcache.bin --out ../out/B --amfi-platform 27; s=$?
check 'BUILD_IMAGE without BUILD_HOME: refused' [ $s = 2 -a "$(grep -c 'no BUILD_HOME' "$T/out.txt")" = 1 ]
rm "$T/xnulinux.conf"

: > "$T/calls"
bs --kc kernelcache.bin --out ../out/A --amfi-platform 27; s=$?
check 'an --out that does not exist: refused, and nothing made' [ $s = 2 -a ! -e "$T/out/A" -a ! -s "$T/calls" ]
bs --kc missing.bin --out ../out/B --amfi-platform 27; s=$?
check 'a missing kernelcache: refused' [ $s = 2 -a ! -s "$T/calls" ]
bs --kc kernelcache.bin --out ../out/B; s=$?
check 'no --amfi-platform: refused' [ $s = 2 -a ! -s "$T/calls" ]
bs --kc kernelcache.bin --out ../out/B --amfi-platform 27 --slot B; s=$?
check 'an argument it does not know: refused' [ $s = 2 -a "$(grep -c 'unknown argument --slot' "$T/out.txt")" = 1 ]
finish
