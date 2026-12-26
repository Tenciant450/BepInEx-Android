LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := $(if $(BEPINEX_ANDROID_MODULE),$(BEPINEX_ANDROID_MODULE),main)
LOCAL_SRC_FILES := main.cpp
LOCAL_CPPFLAGS := -std=c++17 -fexceptions
LOCAL_LDLIBS := -ldl -llog -lz -landroid
include $(BUILD_SHARED_LIBRARY)