# SPDX-License-Identifier: GPL-2.0-only
# BUILD_IMAGE of /etc/xnulinux.conf: the arm64 Ubuntu that scripts/vm-xnu-build.sh and vm-xnu-rebuild.sh expect, for a host
# that is another distribution. BUILD_HOME is mounted over its user's home (docs/ab-upgrade.md, section 2).
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
# lists stay: vm-xnu-build.sh asks apt for its packages again
RUN apt-get update -qq && apt-get install -y -qq sudo wget curl ca-certificates gnupg >/dev/null \
 && wget -qO /etc/apt/trusted.gpg.d/apt.llvm.org.asc https://apt.llvm.org/llvm-snapshot.gpg.key \
 && echo "deb http://apt.llvm.org/noble/ llvm-toolchain-noble-21 main" > /etc/apt/sources.list.d/llvm21.list \
 && apt-get update -qq \
 && apt-get install -y -qq build-essential autoconf automake libtool pkg-config git python3 python3-yaml python3-packaging \
    cmake ninja-build meson bison flex m4 unifdef tcsh pax libbsd-dev uuid-dev libssl-dev zlib1g-dev cpio xz-utils zstd \
    llvm-21 clang-21 lld-21 libmd-dev unzip 7zip p7zip-full >/dev/null
# for the kernelcache's IM4P and the AEA disk images' keys (scripts/ipsw-tool.py)
ADD https://github.com/blacktop/ipsw/releases/download/v3.1.749/ipsw_3.1.749_linux_arm64.tar.gz /tmp/ipsw.tar.gz
RUN tar -C /usr/local/bin -xzf /tmp/ipsw.tar.gz ipsw && rm /tmp/ipsw.tar.gz
# the owner of BUILD_HOME on the host
ARG UID=1000
ARG USER=builder
RUN (userdel -r ubuntu 2>/dev/null || true) && useradd -m -u "$UID" -s /bin/bash "$USER" \
 && echo "$USER ALL=(ALL) NOPASSWD:ALL" > /etc/sudoers.d/builder
USER $USER
