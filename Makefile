# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Andrey Zmushko

CC      ?= gcc
CFLAGS  ?= -std=c11 -Wall -Wextra -Werror -O2
PREFIX  ?= /usr/local

CROSS_CC ?= aarch64-linux-gnu-gcc

all: pcmrelay

pcmrelay: pcmrelay.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

# Static aarch64 binary for Raspberry Pi 4 (no glibc version worries).
cross: pcmrelay-aarch64

pcmrelay-aarch64: pcmrelay.c
	$(CROSS_CC) $(CFLAGS) -static -o $@ $<

install: pcmrelay
	install -D -m 755 pcmrelay $(DESTDIR)$(PREFIX)/bin/pcmrelay

clean:
	rm -f pcmrelay pcmrelay-aarch64

.PHONY: all cross install clean
