CC      := clang
CFLAGS  := -O2 -g -Wall -Wextra -Werror -mmacosx-version-min=13.0 -arch arm64 -arch x86_64
OBJCFLAGS := $(CFLAGS) -fobjc-arc
BUILD   := build

ENGINE_SRC := src/l8_engine.m src/l8_playback.c src/wav_writer.c
FRAMEWORKS := -framework Foundation -framework IOKit -framework IOUSBHost

.PHONY: all tools clean
all: tools

tools: $(BUILD)/l8probe $(BUILD)/l8rec $(BUILD)/l8verify $(BUILD)/l8ctl $(BUILD)/halhost $(BUILD)/l8loop

$(BUILD):
	mkdir -p $@

$(BUILD)/l8probe: tools/l8probe.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< -framework IOKit -framework CoreFoundation

$(BUILD)/l8rec: tools/l8rec.m $(ENGINE_SRC) src/l8_engine.h src/l8_playback.h src/wav_writer.h | $(BUILD)
	$(CC) $(OBJCFLAGS) -o $@ tools/l8rec.m $(ENGINE_SRC) $(FRAMEWORKS)

clean:
	rm -rf $(BUILD)

$(BUILD)/l8verify: tools/l8verify.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $<

UNIT_SRC := tests/unit_tests.c src/l8_clock.c src/l8_ring.c src/l8_playback.c
UNIT_HDR := src/l8_clock.h src/l8_ring.h src/l8_playback.h

$(BUILD)/unit_tests: $(UNIT_SRC) $(UNIT_HDR) | $(BUILD)
	$(CC) -O2 -g -Wall -Wextra -Werror -DL8_TESTING -fsanitize=address,undefined -o $@ $(UNIT_SRC)

$(BUILD)/unit_tests_tsan: $(UNIT_SRC) $(UNIT_HDR) | $(BUILD)
	$(CC) -O2 -g -Wall -Wextra -Werror -DL8_TESTING -fsanitize=thread -o $@ $(UNIT_SRC)

.PHONY: test
test: $(BUILD)/unit_tests $(BUILD)/l8verify
	$(BUILD)/unit_tests
	python3 tests/verify_selftest.py

# --- Core Audio driver bundle -------------------------------------------------------
VERSION := $(shell git describe --always --dirty 2>/dev/null || echo dev)
DRIVER  := $(BUILD)/ZoomL8.driver
DRIVER_SRC := src/l8_plugin.c src/l8_device.m src/l8_engine.m src/l8_clock.c src/l8_ring.c src/l8_playback.c
DRIVER_HDR := src/l8_device.h src/l8_engine.h src/l8_clock.h src/l8_ring.h src/l8_playback.h
SIGN_ID ?= -

.PHONY: driver
driver: $(DRIVER)/Contents/MacOS/ZoomL8

$(DRIVER)/Contents/MacOS/ZoomL8: $(DRIVER_SRC) $(DRIVER_HDR) driver/Info.plist | $(BUILD)
	rm -rf $(DRIVER)
	mkdir -p $(DRIVER)/Contents/MacOS
	sed 's/VERSION/$(VERSION)/g' driver/Info.plist > $(DRIVER)/Contents/Info.plist
	$(CC) $(OBJCFLAGS) -bundle -o $@ $(DRIVER_SRC) \
		-framework CoreAudio -framework CoreFoundation $(FRAMEWORKS)
	codesign --force --sign "$(SIGN_ID)" --timestamp=none $(DRIVER)

$(BUILD)/halhost: tests/halhost.m src/wav_writer.c src/wav_writer.h | $(BUILD)
	$(CC) $(OBJCFLAGS) -o $@ tests/halhost.m src/wav_writer.c -framework CoreAudio $(FRAMEWORKS)

$(BUILD)/l8ctl: tools/l8ctl.m | $(BUILD)
	$(CC) $(OBJCFLAGS) -o $@ $< -framework CoreAudio $(FRAMEWORKS)

$(BUILD)/l8loop: tools/l8loop.m src/wav_writer.c src/wav_writer.h | $(BUILD)
	$(CC) $(OBJCFLAGS) -o $@ tools/l8loop.m src/wav_writer.c -framework CoreAudio -framework Foundation

# Installer package. Unsigned unless PKG_SIGN_ID names a "Developer ID Installer" identity.
PKG := $(BUILD)/zoom-l8-macos-$(VERSION).pkg
PKG_SIGN_ID ?=
.PHONY: pkg
pkg: driver
	rm -rf $(BUILD)/pkgroot && mkdir -p "$(BUILD)/pkgroot/Library/Audio/Plug-Ins/HAL"
	cp -R $(DRIVER) "$(BUILD)/pkgroot/Library/Audio/Plug-Ins/HAL/"
	pkgbuild --root $(BUILD)/pkgroot --identifier nl.jeroenrinzema.zoom-l8 --version "$(VERSION)" \
		--scripts pkg/scripts --install-location / $(if $(PKG_SIGN_ID),--sign "$(PKG_SIGN_ID)") $(PKG)
