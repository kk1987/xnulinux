# SPDX-License-Identifier: GPL-2.0-only
CFLAGS ?= -O2
WARN = -Wall -Wextra -Werror

all: xnu-sound-play xnu-sound-sink

xnu-sound-play: xnu-sound-play.c xnu-sound.h
	$(CC) $(WARN) $(CFLAGS) -o $@ xnu-sound-play.c

xnu-sound-sink: xnu-sound-sink.c xnu-sound.h
	$(CC) $(WARN) $(CFLAGS) -o $@ xnu-sound-sink.c $$(pkg-config --cflags --libs libpipewire-0.3) -lm

clean:
	rm -f xnu-sound-play xnu-sound-sink

.PHONY: all clean
