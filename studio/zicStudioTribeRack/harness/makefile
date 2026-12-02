include ../../../make_common.mk

INC=-I../../.. -I..
CXXFLAGS=-O2 -std=c++17 -fms-extensions -fpermissive -w
BUILD_DIR := build/$(TARGET_PLATFORM)
TRIBE := ../../../audio/engines/tribe

all: test_dsp

# the firmware's drum DSP is C: built as C (g++ -x c keeps one toolchain)
$(BUILD_DIR)/drum808.o: $(TRIBE)/drum808.c
	@mkdir -p $(BUILD_DIR)
	$(CC) -x c -std=gnu99 -O2 -ffp-contract=off -c -o $@ $<

$(BUILD_DIR)/drum909.o: $(TRIBE)/drum909.c
	@mkdir -p $(BUILD_DIR)
	$(CC) -x c -std=gnu99 -O2 -ffp-contract=off -c -o $@ $<

test_dsp: $(BUILD_DIR)/drum808.o $(BUILD_DIR)/drum909.o
	$(CC) $(CXXFLAGS) -o $(BUILD_DIR)/test_dsp test_dsp.cpp $(BUILD_DIR)/drum808.o $(BUILD_DIR)/drum909.o $(INC)
	$(BUILD_DIR)/test_dsp

clean:
	rm -rf build
