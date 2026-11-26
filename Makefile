# Sony-A7R3-RAW-Video — Clean-Room C11 Recorder Core & HIL Simulator Makefile

CC      ?= clang
CFLAGS  := -std=c11 -O3 -Wall -Wextra -Werror -Wpedantic -pthread -Iinclude
LDFLAGS := -lm -pthread

BUILD_DIR := build
HIL_BIN   := $(BUILD_DIR)/hil_camera_bench
ARM_OBJ   := $(BUILD_DIR)/a7r3_craw_recorder_armv7.o
PLAT_OBJ  := $(BUILD_DIR)/a7r3_platform_r3_v310_armv7.o

.PHONY: all test studio armv7-check clean

all: $(HIL_BIN) armv7-check

studio:
	python3 tools/a7r3_virtual_camera_studio.py

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

# 1. Host Hardware-in-the-Loop (HIL) camera simulator & unit test binary
$(HIL_BIN): src/a7r3_craw_recorder.c src/a7r3_platform_r3_v310.c tests/hil_camera_bench.c include/a7r3_craw_protocol.h include/a7r3_craw_recorder.h include/a7r3_platform_r3_v310.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) src/a7r3_craw_recorder.c src/a7r3_platform_r3_v310.c tests/hil_camera_bench.c -o $(HIL_BIN) $(LDFLAGS)

# 2. Bare-metal ARMv7 Cortex-A9 Thumb-2 (-mthumb) freestanding compilation & ABI check
armv7-check: src/a7r3_craw_recorder.c src/a7r3_platform_r3_v310.c include/a7r3_craw_protocol.h include/a7r3_craw_recorder.h include/a7r3_platform_r3_v310.h | $(BUILD_DIR)
	$(CC) --target=armv7-none-eabi -mcpu=cortex-a9 -mthumb -fno-common -ffreestanding -fno-builtin \
		-std=c11 -Os -Wall -Wextra -Werror -Wpedantic -Iinclude \
		-c src/a7r3_craw_recorder.c -o $(ARM_OBJ)
	$(CC) --target=armv7-none-eabi -mcpu=cortex-a9 -mthumb -fno-common -ffreestanding -fno-builtin \
		-std=c11 -Os -Wall -Wextra -Werror -Wpedantic -Iinclude \
		-c src/a7r3_platform_r3_v310.c -o $(PLAT_OBJ)
	@(! nm $(ARM_OBJ) $(PLAT_OBJ) | grep -q "__aeabi_") || (echo "Unexpected libgcc dependency!" && exit 1)
	@(! nm -u $(ARM_OBJ) | grep -q ".") || (echo "Unexpected undefined symbol in recorder!" && exit 1)

test: $(HIL_BIN)
	./$(HIL_BIN) --self-test --out-dir $(BUILD_DIR)/selftest_tmp

clean:
	rm -rf $(BUILD_DIR) tools/lib_a7r3_arw2_dec* tools/__pycache__
