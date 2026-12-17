# gts7lwifi USB shell deliverable.
#
# Host-only checks run anywhere; the iOS half needs clang with an iPhoneOS SDK
# and a Darwin linker. Override the variables for your machine.
#
#   make test          # frame codec, host protocol, shell, relay (Linux)
#   make ios           # arm64 iOS daemon + shell into build/
#   make kernel-check  # print the module build instructions
#
# The kernel half is verified by adding these files to a *copy* of
# drivers/QcomXnuUsbDebug and running its scripts/build.py with the
# pe_kprintf.o.json compile record; see ../README.md and
# ../docs/control-and-screenshot.md.

CC          ?= cc
CLANG       ?= /opt/unixnu-linux/llvm/bin/clang-24
IOS_SDK     ?= /tmp/opencode/iPhoneOS17.5-sdk/iPhoneOS17.5.sdk
IOS_LD64    ?= /opt/unixnu-linux/llvm/bin/ld64.lld
BUILD       ?= build

IOS_FLAGS = -target arm64-apple-ios17.0 -isysroot $(IOS_SDK) -fuse-ld=lld \
            -O2 -Wall -Wextra

.PHONY: all test host-test ios kernel-check clean

# The two module units are already in drivers/QcomXnuUsbDebug/kernel; the
# module itself is built from drivers/QcomXnuUsbDebug/scripts/build.py.

all: test

host-test: $(BUILD)/test_frame $(BUILD)/gts7sh-host $(BUILD)/gts7usb-shell-host
	$(BUILD)/test_frame
	python3 tests/test_proto.py
	python3 tests/test_stage_cache.py
	RELAY_EXE=$(BUILD)/gts7usb-shell-host python3 tests/test_relay.py
	printf 'echo shell-ok\nexit\n' | $(BUILD)/gts7sh-host >/dev/null && echo "shell: ok"
	sh tests/test_shell.sh >/dev/null

test: host-test

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/test_frame: tests/test_frame.c ../kernel/Gts7UsbFrame.c ../kernel/Gts7UsbFrame.h | $(BUILD)
	$(CC) -O1 -Wall -Wextra -I ../kernel -o $@ tests/test_frame.c ../kernel/Gts7UsbFrame.c

$(BUILD)/gts7sh-host: shell/gts7sh.c | $(BUILD)
	$(CC) -O1 -Wall -Wextra -o $@ shell/gts7sh.c

$(BUILD)/gts7usb-shell-host: userland/gts7usb-shell.c ../kernel/QcomUsbShell.h | $(BUILD)
	$(CC) -D_GNU_SOURCE -O1 -Wall -Wextra -I ../kernel -o $@ userland/gts7usb-shell.c

ios: $(BUILD)/gts7usb-shell $(BUILD)/gts7sh

$(BUILD)/gts7usb-shell: userland/gts7usb-shell.c ../kernel/QcomUsbShell.h | $(BUILD)
	PATH=$(dir $(CLANG)):$$PATH $(CLANG) $(IOS_FLAGS) -I ../kernel -o $@ userland/gts7usb-shell.c

$(BUILD)/gts7sh: shell/gts7sh.c | $(BUILD)
	PATH=$(dir $(CLANG)):$$PATH $(CLANG) $(IOS_FLAGS) -o $@ shell/gts7sh.c

kernel-check:
	@echo "Copy drivers/QcomXnuUsbDebug to a scratch dir, add QcomUsbShell.c,"
	@echo "and Gts7UsbFrame.c to UNITS, then run scripts/build.py with the"
	@echo "pe_kprintf.o.json record; see ../README.md and docs/control-and-screenshot.md."

clean:
	rm -f $(BUILD)/test_frame $(BUILD)/gts7sh-host \
	      $(BUILD)/gts7usb-shell-host $(BUILD)/gts7usb-shell $(BUILD)/gts7sh
