# =====================================================================
# W317 watch 模块 —— 已适配 ANTISW3 (ms_code) 基线。
#
# 接入方只需 3 步即可编译：
#   1. 把本文件拷贝为 <ms_code>/make/watch/watch.mk
#      （基线在 COMPONENT=watch 时通过 Makefile.modules 的
#        include $(call GETMAKEPATH,$(COMPONENT)) 加载它，
#        加载路径固定为 make/<组件>/<组件>.mk）
#   2. 把 device/w317 下除 README.md、watch.mk 外的全部内容
#      拷贝到 <ms_code>/external/watch/
#   3. 在 <ms_code>/ANTISW3.modules 里追加（预编译 SDK 库必须进 LINKLIBLIST）：
#        COMPLIBS_DBG += watch
#        LINKLIBLIST += external/watch/sdk/lib/libtc_iot_sdk.a
#        LINKLIBLIST += external/watch/sdk/lib/libImSDK.a
#      注意：
#      - watch_usersig.c 用 zlib 压缩 UserSig，且基线 zlib 以 -DZ_PREFIX 编译，
#        需要额外把 zlib 编译并链接进来（否则 z_deflate 等未定义）：
#        COMPLIBS += zlib
#        EXPORTLIBS += zlib
# =====================================================================

WATCH_MODULE_ROOT ?= external/watch
WATCH_SDK_ROOT ?= $(WATCH_MODULE_ROOT)/sdk

# ---------------- 基线头文件路径（ANTISW3 / ms_code） ----------------
MINCPATH += RTOS/export/inc \
    CAF/Template/include \
    MS_Ref/export/inc \
    MS_MMI_Main/source/mmi_utility/h \
    MS_MMI_Main/source/mmi_app/app/wlan/h \
    MS_MMI_Main/source/mmi_kernel/include \
    MS_MMI_Main/source/mmi_service/export/inc \
    ual/inc \
    ual/inc/tele \
    external/libc/h \
    external/libc/h/sys \
    external/libc \
    DAPS/export/inc \
    DAPS/source/common/inc \
    Third-party/zlib/source/inc \
    Third-party/zlib/include

ifeq ($(strip $(IPVERSION_SUPPORT)), V4_V6)
MINCPATH += DAPS/export/inc/tcpip6
MCFLAG_OPT += -DIPV6_SUPPORT
else
MINCPATH += DAPS/export/inc/tcpip
endif

# ---------------- watch 自身头文件 ----------------
MINCPATH += \
    $(WATCH_MODULE_ROOT)/include \
    $(WATCH_MODULE_ROOT)/platform/common \
    $(WATCH_MODULE_ROOT)/platform/w317 \
    $(WATCH_MODULE_ROOT)/message \
    $(WATCH_MODULE_ROOT)/third_party/cJSON \
    $(WATCH_MODULE_ROOT)/third_party/cJSON_compat \
    $(WATCH_SDK_ROOT)/include/iot \
    $(WATCH_SDK_ROOT)/include/im

MSRCPATH += \
    $(WATCH_MODULE_ROOT)/app \
    $(WATCH_MODULE_ROOT)/auth \
    $(WATCH_MODULE_ROOT)/media \
    $(WATCH_MODULE_ROOT)/message \
    $(WATCH_MODULE_ROOT)/signaling \
    $(WATCH_MODULE_ROOT)/platform/common \
    $(WATCH_MODULE_ROOT)/platform/w317 \
    $(WATCH_MODULE_ROOT)/third_party/cJSON

SOURCES += \
    watch_app.c \
    watch_config.c \
    watch_usersig.c \
    watch_media.c \
    watch_message.c \
    watch_message_im.c \
    watch_signal_codec.c \
    watch_signaling.c \
    watch_media_iot.c \
    watch_entry_w317.c \
    watch_platform_w317.c \
    watch_media_source_w317.c \
    watch_video_receiver_w317.c \
    cJSON.c

# armclang 的 C99 + GNU 扩展，watch 核心使用 GNU C99 语法
CFLAGS += --c99 --gnu

# 基线 zlib 用 -DZ_PREFIX 编译（符号是 z_deflate 等），
# watch_usersig.c 也必须带 -DZ_PREFIX，才能链接到基线的 zlib。
MCFLAG_OPT += -DZ_PREFIX
