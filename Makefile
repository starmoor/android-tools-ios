# android-tools-ios — Wired USB-C adb & fastboot for jailbroken iOS
#
# Defaults to Theos iPhoneOS16.5 SDK + sibling iUSBHost repo.
# Override via:
#   make SDK=/path/to/iPhoneOS.sdk IUSBHOST_DIR=/path/to/iUSBHost

SDK          ?= $(HOME)/theos/sdks/iPhoneOS16.5.sdk
IUSBHOST_DIR ?= $(CURDIR)/../iUSBHost
ARCH         ?= arm64
IOS_MIN      ?= 14.0
CC           ?= /usr/bin/clang
LDID         ?= ldid

BUILD_DIR    := build/$(ARCH)

CFLAGS := -arch $(ARCH) -isysroot $(SDK) -miphoneos-version-min=$(IOS_MIN) \
          -O2 -Wall -Wextra -Wno-unused-parameter -Isrc -I$(IUSBHOST_DIR)/include

LDFLAGS_BASE := -arch $(ARCH) -isysroot $(SDK) -miphoneos-version-min=$(IOS_MIN) \
                -framework CoreFoundation -framework IOKit -lpthread

LDFLAGS_ADB := $(LDFLAGS_BASE) -framework Security
LDFLAGS_FB  := $(LDFLAGS_BASE)

LIBIUH := $(IUSBHOST_DIR)/build/$(ARCH)/libiuh.a

COMMON_USB_SRC := src/common/at_usb.c
COMMON_RSA_SRC := src/common/at_rsa.c

ADB_SRCS := $(COMMON_USB_SRC) $(COMMON_RSA_SRC) \
            src/adb/adb_transport.c \
            src/adb/adb_shell.c \
            src/adb/adb_sync.c \
            src/adb/adb_extra.c \
            src/adb/adb_ui.c \
            src/adb/main.c

FB_SRCS  := $(COMMON_USB_SRC) \
            src/fastboot/fb_proto.c \
            src/fastboot/main.c

ADB_BIN := $(BUILD_DIR)/adb
FB_BIN  := $(BUILD_DIR)/fastboot

.PHONY: all clean deb-rootless deb-roothide deb

all: $(ADB_BIN) $(FB_BIN)

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(LIBIUH):
	$(MAKE) -C $(IUSBHOST_DIR) ARCH=$(ARCH) build/$(ARCH)/libiuh.a

$(ADB_BIN): $(ADB_SRCS) $(LIBIUH) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(ADB_SRCS) $(LIBIUH) $(LDFLAGS_ADB) -o $@

$(FB_BIN): $(FB_SRCS) $(LIBIUH) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(FB_SRCS) $(LIBIUH) $(LDFLAGS_FB) -o $@

deb-rootless:
	./packaging/build-deb.sh rootless

deb-roothide:
	./packaging/build-deb.sh roothide

deb: deb-rootless deb-roothide

clean:
	rm -rf build dist
