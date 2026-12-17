// Copyright (c) 2026 Tencent. All rights reserved.
//
// W317 watch 入口实现。
//
// watch_start() 创建一个后台 POSIX 线程并立即返回，线程内完成：
//   1. 等待数据网络可用（蜂窝或 Wi-Fi）；
//   2. 加载编译期配置并用 RTC 时间生成两份 UserSig；
//   3. 初始化 IM 后端（信令）、TRTC 媒体（音视频）与 watch app；
//   4. 进入 tick 循环驱动信令超时与自动接听。
//
// watch_stop() 置位停止标志并等待线程退出。

#include "watch_w317.h"

#include "watch/app.h"
#include "watch/config.h"
#include "watch/media.h"
#include "watch/message.h"
#include "watch/platform.h"

#include "watch_media_iot.h"
#include "watch_media_source_w317.h"
#include "watch_message_im.h"
#include "watch_video_receiver_w317.h"

#include "tc_iot.h"
#include "tc_iot_av.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "sci_types.h"
#include "os_api.h"
#include "ual_networkmgr.h"
#include "dal_time.h"

#define WATCH_TAG "[watch] "
#define WATCH_NETWORK_TIMEOUT_MS 60000u
#define WATCH_TICK_INTERVAL_MS 20u
#define WATCH_TASK_STACK_SIZE (64 * 1024)
#define WATCH_TASK_PRIORITY 50

/* 2000-01-01 00:00:00 UTC（TM_GetTotalSeconds 基准）到 Unix epoch 的秒数偏移。 */
#define WATCH_EPOCH_OFFSET_SEC 946684800LL

/* ----------------------------- 全局对象 ---------------------------- */

static watch_config_t g_config;
static watch_message_backend_t g_im_backend;
static watch_message_t *g_message;
static watch_media_backend_t g_media_backend;
static watch_iot_media_t *g_media_iot;
static watch_iot_media_input_t g_media_input;
static watch_media_t *g_media;
static watch_app_t *g_app;

static pthread_t g_task;
static volatile int g_running;
static int g_started;
static int g_iot_inited;

/* ----------------------------- 回调 -------------------------------- */

static void watch_w317_audio_frame_received(const tc_iot_audio_frame *frame) {
  watch_media_source_w317_playout_audio(frame);
}

static void watch_w317_video_frame_received(const tc_iot_video_frame *frame) {
  watch_video_receiver_w317_on_frame(frame);
}

static tc_iot_av_observer_s g_observer = {
    .on_audio_frame_received = watch_w317_audio_frame_received,
    .on_video_frame_received = watch_w317_video_frame_received,
};

static void watch_w317_message_text(const char *from_user_id, const char *text,
                                    void *user_data) {
  (void)user_data;
  SCI_TraceLow(WATCH_TAG "text from %s: %s\n",
               from_user_id ? from_user_id : "", text ? text : "");
  if (g_app) {
    watch_app_receive_text(g_app, from_user_id, text);
  }
}

static void watch_w317_message_status(int online, int code,
                                      const char *description, void *user_data) {
  (void)user_data;
  SCI_TraceLow(WATCH_TAG "IM status online=%d code=%d %s\n", online, code,
               (description && description[0]) ? description : "OK");
}

static void watch_w317_plain_text(const char *from_user_id, const char *text,
                                  void *user_data) {
  (void)user_data;
  SCI_TraceLow(WATCH_TAG "message from %s: %s\n",
               from_user_id ? from_user_id : "", text ? text : "");
}

static void watch_w317_call_state(watch_call_state_t state,
                                  const char *peer_user_id, void *user_data) {
  (void)user_data;
  SCI_TraceLow(WATCH_TAG "call state=%d peer=%s\n", (int)state,
               peer_user_id ? peer_user_id : "");
}

/* ----------------------------- 平台辅助 ---------------------------- */

/* 返回 RTC 墙钟时间的 Unix epoch 秒，用于生成 UserSig。 */
static int64_t watch_w317_epoch_sec(void) {
  return (int64_t)TM_GetTotalSeconds() + WATCH_EPOCH_OFFSET_SEC;
}

/* 判断是否已有可用数据链路（蜂窝或 Wi-Fi）。 */
static int watch_w317_is_network_ready(void) {
  ual_networkmgr_all_routes_status_t status;
  if (ual_networkmgr_get_all_net_info(&status) != UAL_NETWORKMGR_SUCCESS) {
    return 0;
  }
  if (status.network_status[UAL_NETWORKMGR_ROUTE_WIFI].net_status ==
          UAL_NETWORKMGR_WIFI_ROUTE_CONNECT_AVAILABLE ||
      status.network_status[UAL_NETWORKMGR_ROUTE_CELLULAR].net_status ==
          UAL_NETWORKMGR_CELL_ROUTE_CONNECT_AVAILABLE) {
    return 1;
  }
  return 0;
}

static int watch_w317_wait_network(uint32_t timeout_ms) {
  uint64_t start = watch_platform_now_ms();
  uint64_t last_log = 0;
  while (watch_platform_now_ms() - start < timeout_ms) {
    if (watch_w317_is_network_ready()) {
      SCI_TraceLow(WATCH_TAG "network ready\n");
      return 0;
    }
    uint64_t now = watch_platform_now_ms();
    if (now - last_log >= 5000) {
      SCI_TraceLow(WATCH_TAG "waiting for network...\n");
      last_log = now;
    }
    watch_platform_sleep_ms(500);
  }
  return -1;
}

/* tc_iot 基础初始化：房间号经 region 传入，两端必须一致。 */
static int watch_w317_iot_init(void) {
  tc_iot_config_s config;
  memset(&config, 0, sizeof(config));
  config.storage_path = g_config.storage_path;
  config.region = g_config.room_id;
  config.log_level = TC_IOT_LOG_LEVEL_INFO;
  if (tc_iot_init(&config) != TC_IOT_ERR_SUCCESS) {
    return -1;
  }
  g_iot_inited = 1;
  return 0;
}

/* ----------------------------- 清理 -------------------------------- */

static void watch_w317_cleanup(void) {
  if (g_app) {
    watch_app_destroy(g_app);
    g_app = NULL;
  }
  /* 先销毁 watch_media（会回调到 g_media_iot 上下文），再销毁后端。 */
  if (g_media) {
    watch_media_destroy(g_media);
    g_media = NULL;
  }
  if (g_media_iot) {
    watch_iot_media_destroy(g_media_iot); /* 内部会 leave 并 tc_iot_av_deinit */
    g_media_iot = NULL;
  }
  watch_video_receiver_w317_deinit();
  if (g_message) {
    watch_message_destroy(g_message);
    g_message = NULL;
  }
  if (g_im_backend.user_data) {
    watch_message_im_backend_destroy(&g_im_backend);
  }
  if (g_iot_inited) {
    (void)tc_iot_deinit();
    g_iot_inited = 0;
  }
}

/* ----------------------------- 任务主体 ---------------------------- */

static void *watch_w317_task(void *arg) {
  (void)arg;
  SCI_TraceLow(WATCH_TAG "task start\n");

  if (watch_w317_wait_network(WATCH_NETWORK_TIMEOUT_MS) != 0) {
    SCI_TraceLow(WATCH_TAG "wait network timeout\n");
    goto exit;
  }

  watch_config_init(&g_config);
  if (watch_config_load(&g_config) != 0) {
    SCI_TraceLow(WATCH_TAG "config load failed\n");
    goto exit;
  }
  /* watch_config_load 内部用 time(NULL) 生成过一次 UserSig，但基线 time()
     基准非 Unix epoch，这里用 RTC 时间重新生成一次，保证有效期正确。 */
  if (watch_config_generate_usersigs(&g_config, watch_w317_epoch_sec()) != 0) {
    SCI_TraceLow(WATCH_TAG "usersig generate failed\n");
    goto exit;
  }

  if (watch_message_im_backend_create(&g_im_backend) != 0) {
    SCI_TraceLow(WATCH_TAG "im backend create failed\n");
    goto exit;
  }

  watch_message_config_t msg_config;
  memset(&msg_config, 0, sizeof(msg_config));
  msg_config.sdk_app_id = strtoull(g_config.im_sdk_app_id, NULL, 10);
  msg_config.user_id = g_config.device_id;
  msg_config.user_sig = g_config.im_usersig;
  msg_config.data_path = g_config.im_data_path;
  msg_config.on_text = watch_w317_message_text;
  msg_config.on_status = watch_w317_message_status;
  msg_config.backend = g_im_backend;
  g_message = watch_message_create(&msg_config);
  if (!g_message) {
    SCI_TraceLow(WATCH_TAG "message create failed\n");
    goto cleanup;
  }

  if (watch_iot_media_create(&g_media_iot, &g_media_backend) != 0) {
    SCI_TraceLow(WATCH_TAG "media backend create failed\n");
    goto cleanup;
  }
  g_media = watch_media_create(&g_media_backend);
  if (!g_media) {
    SCI_TraceLow(WATCH_TAG "media create failed\n");
    goto cleanup;
  }
  if (watch_media_source_w317_create(&g_media_input) != 0 ||
      watch_iot_media_set_input(g_media_iot, &g_media_input) != 0) {
    SCI_TraceLow(WATCH_TAG "media input set failed\n");
    goto cleanup;
  }
  if (watch_video_receiver_w317_init() != 0) {
    SCI_TraceLow(WATCH_TAG "video receiver init failed\n");
    goto cleanup;
  }
  if (watch_w317_iot_init() != 0) {
    SCI_TraceLow(WATCH_TAG "tc_iot init failed\n");
    goto cleanup;
  }
  if (watch_iot_media_enter(g_media_iot, &g_observer) != 0) {
    SCI_TraceLow(WATCH_TAG "media enter failed\n");
    goto cleanup;
  }

  watch_app_config_t app_config;
  memset(&app_config, 0, sizeof(app_config));
  app_config.user_id = g_config.device_id;
  app_config.auto_accept_delay_sec = g_config.auto_accept_delay_sec;
  app_config.call_timeout_sec = g_config.call_timeout_sec;
  app_config.message = g_message;
  app_config.media = g_media;
  app_config.send_signal = NULL; /* 信令走 IM 文本消息 */
  app_config.on_text = watch_w317_plain_text;
  app_config.on_call_state = watch_w317_call_state;
  g_app = watch_app_create(&app_config);
  if (!g_app) {
    SCI_TraceLow(WATCH_TAG "app create failed\n");
    goto cleanup;
  }

  if (watch_app_start(g_app) != 0) {
    SCI_TraceLow(WATCH_TAG "app start failed\n");
    goto cleanup;
  }

  SCI_TraceLow(WATCH_TAG "watch running: device_id=%s room=%s\n",
               g_config.device_id, g_config.room_id);

  while (g_running) {
    watch_app_tick(g_app, watch_platform_now_ms());
    watch_platform_sleep_ms(WATCH_TICK_INTERVAL_MS);
  }

  SCI_TraceLow(WATCH_TAG "task stopping\n");

cleanup:
  watch_w317_cleanup();

exit:
  SCI_TraceLow(WATCH_TAG "task exit\n");
  return NULL;
}

/* ----------------------------- 对外入口 ---------------------------- */

int watch_start(void) {
  if (g_started) {
    return 0;
  }
  g_running = 1;

  pthread_attr_t attr;
  memset(&attr, 0, sizeof(attr));
  attr.stack_size = WATCH_TASK_STACK_SIZE;
  attr.sched_priority = WATCH_TASK_PRIORITY;

  if (pthread_create(&g_task, &attr, watch_w317_task, NULL) != 0) {
    g_running = 0;
    SCI_TraceLow(WATCH_TAG "create task failed\n");
    return -1;
  }
  g_started = 1;
  return 0;
}

int watch_stop(void) {
  if (!g_started) {
    return 0;
  }
  g_running = 0;
  pthread_join(g_task, NULL);
  g_started = 0;
  SCI_TraceLow(WATCH_TAG "stopped\n");
  return 0;
}
