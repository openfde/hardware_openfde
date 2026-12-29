LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := fde_codec_test
LOCAL_SRC_FILES := fde_codec_test.cpp
LOCAL_SHARED_LIBRARIES := \
    libandroid \
    liblog \
    libmediandk
LOCAL_CFLAGS := -Wall
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := egl_ahb_test
LOCAL_SRC_FILES := egl_ahb_test.cpp
LOCAL_SHARED_LIBRARIES := \
    libandroid \
    libEGL \
    libGLESv2 \
    liblog
LOCAL_CFLAGS := -Wall
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := egl_codec_test
LOCAL_SRC_FILES := egl_codec_test.cpp
LOCAL_SHARED_LIBRARIES := \
    libandroid \
    libEGL \
    libGLESv2 \
    liblog \
    libmediandk
LOCAL_CFLAGS := -Wall
include $(BUILD_EXECUTABLE)
