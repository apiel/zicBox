include ../../../make_common.mk

INC=-I../../.. -I..
BUILD_DIR := build/$(TARGET_PLATFORM)
ALSA=`$(PKG_CONFIG) --cflags --libs alsa`
SFML=-lsfml-graphics -lsfml-window -lsfml-system

SCREENSHOT_DIR := build/screenshots

all: build_zic run

# The UI is rendered with the software draw library into a CPU framebuffer and
# uploaded as a single SFML texture, so no OpenGL draw calls are issued.
# Use `make build_zic SCREEN_BUFFER_W=2048 SCREEN_BUFFER_H=2048` on small
# machines to shrink the framebuffer.
SCREEN_BUFFER_W ?= 8192
SCREEN_BUFFER_H ?= 4096

# The TribeRack drum DSP (808 / 909 from the FM-1 firmware) is plain C99: built
# as C (g++ -x c keeps the one toolchain) and linked in.
TRIBE_DIR := ../../../audio/engines/tribe
TRIBE_OBJ := $(BUILD_DIR)/drum808.o $(BUILD_DIR)/drum909.o

$(BUILD_DIR)/%.o: $(TRIBE_DIR)/%.c $(wildcard $(TRIBE_DIR)/*.h)
	@mkdir -p $(BUILD_DIR)
	$(CC) -x c -std=gnu99 -O2 -ffp-contract=off -c -o $@ $<

build_zic: $(TRIBE_OBJ)
	@mkdir -p $(BUILD_DIR)
	$(CC) -O2 -g -std=c++17 -fms-extensions -fpermissive -w -o $(BUILD_DIR)/zic zic.cpp $(TRIBE_OBJ) -DZIC_SCREEN_BUFFER_W=$(SCREEN_BUFFER_W) -DZIC_SCREEN_BUFFER_H=$(SCREEN_BUFFER_H) $(INC) $(ALSA) $(CFLAGS) $(LDFLAGS) $(SFML)

run:
	$(BUILD_DIR)/zic

# Render the four engines plus the narrow layout without needing sound, then
# check the captures are real images rather than empty frames.
screenshots: build_zic
	@mkdir -p $(SCREENSHOT_DIR)
	@for t in 0 1 2 3; do \
		echo "rendering track $$t"; \
		ZIC_SILENT=1 ZIC_SCREENSHOT=$(CURDIR)/$(SCREENSHOT_DIR)/track$$t.png ZIC_DEMO=1 ZIC_TRACK=$$t $(BUILD_DIR)/zic || exit 1; \
	done
	@echo "rendering narrow layout"
	@ZIC_SILENT=1 ZIC_SCREENSHOT=$(CURDIR)/$(SCREENSHOT_DIR)/narrow.png ZIC_DEMO=1 ZIC_NARROW=1 ZIC_TRACK=1 $(BUILD_DIR)/zic || exit 1
	@for f in $(SCREENSHOT_DIR)/*.png; do \
		size=$$(stat -c%s "$$f"); \
		test $$size -gt 20000 || { echo "screenshot too small: $$f ($$size bytes)"; exit 1; }; \
		echo "ok $$f ($$size bytes)"; \
	done

clean:
	rm -rf build