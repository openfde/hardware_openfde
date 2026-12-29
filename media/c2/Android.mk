LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)

LOCAL_MODULE := android.hardware.media.c2@1.2-service-openfde
LOCAL_MODULE_TAGS := optional
LOCAL_PROPRIETARY_MODULE := true
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_VINTF_FRAGMENTS := android.hardware.media.c2@1.2-service-openfde.xml
LOCAL_INIT_RC := android.hardware.media.c2@1.2-service-openfde.rc

LOCAL_REQUIRED_MODULES := \
    media_codecs_openfde_c2.xml

LOCAL_SRC_FILES := \
    service.cpp \
    OpenfdeBridge.cpp \
    C2OpenfdeVideoDecodeInterface.cpp \
    C2OpenfdeVideoDecodeComponent.cpp

LOCAL_SHARED_LIBRARIES := \
    android.hardware.media.c2@1.2 \
    libbase \
    libbinder \
    libcodec2_hidl@1.2 \
    libcodec2_soft_common \
    libcodec2_vndk \
    libcutils \
    libhidlbase \
    libhwbinder \
    liblog \
    libstagefright_foundation \
    libutils

LOCAL_C_INCLUDES := \
    frameworks/av/media/codec2/vndk/include \
    frameworks/av/media/codec2/vndk/internal \
    frameworks/av/media/codec2/core/include

LOCAL_CFLAGS := -Wall

include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := media_codecs_openfde_c2.xml
LOCAL_MODULE_TAGS := optional
LOCAL_MODULE_CLASS := ETC
LOCAL_PROPRIETARY_MODULE := true
LOCAL_SRC_FILES := media_codecs_openfde_c2.xml
include $(BUILD_PREBUILT)

include $(call all-makefiles-under,$(LOCAL_PATH))
