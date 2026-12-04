CC      := clang
CFLAGS  := -O2 -g -Wall -Wextra -Werror -mmacosx-version-min=13.0 -arch arm64 -arch x86_64
OBJCFLAGS := $(CFLAGS) -fobjc-arc
BUILD   := build

ENGINE_SRC := src/l8_engine.m src/wav_writer.c
FRAMEWORKS := -framework Foundation -framework IOKit -framework IOUSBHost

.PHONY: all tools clean
all: tools

tools: $(BUILD)/l8probe $(BUILD)/l8rec $(BUILD)/l8verify

$(BUILD):
	mkdir -p $@

$(BUILD)/l8probe: tools/l8probe.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< -framework IOKit -framework CoreFoundation

$(BUILD)/l8rec: tools/l8rec.m $(ENGINE_SRC) src/l8_engine.h src/wav_writer.h | $(BUILD)
	$(CC) $(OBJCFLAGS) -o $@ tools/l8rec.m $(ENGINE_SRC) $(FRAMEWORKS)

clean:
	rm -rf $(BUILD)

$(BUILD)/l8verify: tools/l8verify.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $<

$(BUILD)/unit_tests: tests/unit_tests.c src/l8_clock.c src/l8_ring.c src/l8_clock.h src/l8_ring.h | $(BUILD)
	$(CC) -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -o $@ tests/unit_tests.c src/l8_clock.c src/l8_ring.c

$(BUILD)/unit_tests_tsan: tests/unit_tests.c src/l8_clock.c src/l8_ring.c src/l8_clock.h src/l8_ring.h | $(BUILD)
	$(CC) -O2 -g -Wall -Wextra -Werror -fsanitize=thread -o $@ tests/unit_tests.c src/l8_clock.c src/l8_ring.c

.PHONY: test
test: $(BUILD)/unit_tests $(BUILD)/l8verify
	$(BUILD)/unit_tests
	python3 tests/verify_selftest.py
