# SPDX-License-Identifier: GPL-2.0-only
CFLAGS ?= -O2 -g -Wall -Wextra
xnu-vnc: xnu-vnc.c
	$(CC) $(CFLAGS) $(shell pkg-config --cflags libvncserver) -o $@ $< $(shell pkg-config --libs libvncserver)
clean:
	rm -f xnu-vnc
