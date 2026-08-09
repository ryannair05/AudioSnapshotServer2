THEOS_DEVICE_IP = 192.168.1.177

INSTALL_TARGET_PROCESSES = mediaserverd

FINALPACKAGE = 1

THEOS_PACKAGE_SCHEME=rootless

export TARGET := iphone:clang:latest:15.0

include $(THEOS)/makefiles/common.mk

TWEAK_NAME = AudioSnapshotServer
$(TWEAK_NAME)_FILES = Tweak.cpp CaptureEngine.cpp FeatureAnalyzer.cpp FeatureServer.cpp
$(TWEAK_NAME)_FRAMEWORKS = AudioToolbox Accelerate
$(TWEAK_NAME)_LIBRARIES = substrate
$(TWEAK_NAME)_CCFLAGS += \
	-std=c++17 \
	-fblocks \
	-Wall \
	-Wextra \
	-Wshadow \
	-Wshorten-64-to-32 \
	-Wimplicit-fallthrough \
	-Werror=return-type
OPTFLAG = -O3

ARCHS = arm64 arm64e

include $(THEOS_MAKE_PATH)/tweak.mk
