CC := g++

# GCC 15 emits the `.base64` assembler directive, which binutils older than
# 2.44 rejects. If the default g++ output can't be assembled, fall back to an
# older installed g++ (override anyway with `make CC=...`).
ifeq ($(shell echo '.base64 "AAAA"' | as -o /dev/null - 2>&1 >/dev/null | grep -c base64),1)
ifeq ($(shell $(CC) -dumpversion | cut -d. -f1 | grep -cE '^(1[5-9]|[2-9][0-9])$$'),1)
CC_FALLBACK := $(firstword $(foreach v,14 13 12,$(shell command -v g++-$(v))))
ifneq ($(CC_FALLBACK),)
$(info make_common: g++ >= 15 with old binutils, using $(CC_FALLBACK))
CC := $(CC_FALLBACK)
endif
endif
endif

PKG_CONFIG := pkg-config

MAKEFILE_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

#BUILDROOT_ZERO2W64_DIR=$(MAKEFILE_DIR)/../zicOs/zero2w64/output
BUILDROOT_ZERO2W64_DIR=$(MAKEFILE_DIR)/os/zero2w64/output
CC_ZERO2W64 := $(BUILDROOT_ZERO2W64_DIR)/host/bin/aarch64-linux-g++

BUILDROOT_RPI4_DIR=$(MAKEFILE_DIR)/os/rpi4/output
CC_RPI4 := $(BUILDROOT_RPI4_DIR)/host/bin/aarch64-linux-g++

ifeq ($(cc),rpi4)
	RPI := -DIS_RPI=1
	CC := $(CC_RPI4)
	TARGET_PLATFORM := arm64
	SYSROOT := $(BUILDROOT_RPI4_DIR)/staging

	CFLAGS += --sysroot=$(SYSROOT) -I$(SYSROOT)/usr/include
	LDFLAGS += --sysroot=$(SYSROOT) -L$(SYSROOT)/usr/lib -L$(SYSROOT)/lib

	PKG_CONFIG := PKG_CONFIG_SYSROOT_DIR=$(SYSROOT) PKG_CONFIG_PATH=$(SYSROOT)/usr/lib/pkgconfig pkg-config
endif

ifeq ($(cc),arm64)
	RPI := -DIS_RPI=1
	CC := $(CC_ZERO2W64)
	TARGET_PLATFORM := arm64
	SYSROOT := $(BUILDROOT_ZERO2W64_DIR)/staging

	CFLAGS += --sysroot=$(SYSROOT) -I$(SYSROOT)/usr/include
	LDFLAGS += --sysroot=$(SYSROOT) -L$(SYSROOT)/usr/lib -L$(SYSROOT)/lib

	PKG_CONFIG := PKG_CONFIG_SYSROOT_DIR=$(SYSROOT) PKG_CONFIG_PATH=$(SYSROOT)/usr/lib/pkgconfig pkg-config
endif

# if TARGET_PLATFORM is not set and uname -m is x86_64, then we are on x86
# else we are on arm, let's use generic folder `arm` if nothing specified.
ifeq ($(TARGET_PLATFORM),)
	ifeq ($(shell uname -m),x86_64)
		TARGET_PLATFORM := x86
	else
		TARGET_PLATFORM := arm
		RPI := -DIS_RPI=1
	endif
endif
