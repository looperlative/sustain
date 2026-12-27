# Copyright (C) 2026 Robert Amstadt
# SPDX-License-Identifier: GPL-3.0-only

# Native (host) build of the Sustain, for testing on the development machine.
# The build that ships to the MOD device is ./build-mod.sh - it cross-compiles
# with the LoopPad rootfs toolchain and packages a tarball.
#
#   make            native bundle in sustain.lv2/
#   make test       build native and run the offline DSP checks
#   make verify     load the native bundle with lilv and check it
#   make install    copy the bundle to ~/.lv2
#   make images     regenerate the modgui screenshots and thumbnails
#   make clean

CC = gcc
# -I is not optional: sustain.c includes <lv2/core/lv2.h>, which lives under
# /usr/include on a machine with lv2-dev installed but is not something the
# compiler finds by itself on every distribution.
CFLAGS = -Wall -Wextra -std=c99 -fPIC -DPIC -O3 -ffast-math -fvisibility=hidden \
         -I/usr/include
LDFLAGS = -shared -Wl,-z,nodelete -Wl,--no-undefined

BUNDLE = sustain.lv2
PLUGIN = sustain.so
SRC = sustain.c
OBJ = sustain.o

# Everything that goes in the bundle. modgui/ is a directory, so it is handled
# separately below - the .ttl files are the only flat ones. One .so carries both
# the mono and the stereo pedal, hence two DSP TTLs against one binary.
TTL = manifest.ttl sustain.ttl sustain_stereo.ttl modgui.ttl

all: $(BUNDLE)

$(BUNDLE): $(PLUGIN) $(TTL) modgui
	mkdir -p $(BUNDLE)
	cp $(PLUGIN) $(TTL) $(BUNDLE)
	cp -r modgui $(BUNDLE)/

$(PLUGIN): $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ -lm

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

# --- offline DSP checks ----------------------------------------------------
# Drives the real LV2 entry points of the native .so. See the header comment in
# tools/test-dsp.c for what each check is guarding against - all of them stand
# for failures that are silent at build time.
TEST_BIN = build-test/test-dsp

test: $(TEST_BIN) $(PLUGIN)
	@./$(TEST_BIN) ./$(PLUGIN)

$(TEST_BIN): tools/test-dsp.c
	@mkdir -p build-test
	$(CC) -Wall -Wextra -O2 -I/usr/include -o $@ $< -ldl -lm

# --- modgui artwork --------------------------------------------------------
images:
	python3 tools/make-modgui-images.py

# --- lilv verification of the native bundle --------------------------------
# build-mod.sh runs the same check against the cross-built bundle.
verify: $(BUNDLE)
	python3 tools/verify-bundle.py $(BUNDLE)

install: $(BUNDLE)
	mkdir -p $(HOME)/.lv2
	cp -r $(BUNDLE) $(HOME)/.lv2/

clean:
	rm -f $(OBJ) $(PLUGIN)
	rm -rf $(BUNDLE) build-test

.PHONY: all test images verify install clean
