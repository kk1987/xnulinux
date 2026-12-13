# SPDX-License-Identifier: GPL-2.0-only
# Built by checks.sh in the guest (against the running kernel and ../../fki.h).
obj-m += vmcheck.o
vmcheck-y := main.o asm.o
ccflags-y += -I$(src)/fki-ko
