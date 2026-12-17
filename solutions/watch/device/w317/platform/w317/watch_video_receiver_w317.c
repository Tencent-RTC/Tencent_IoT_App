// Copyright (c) 2026 Tencent. All rights reserved.
//
// W317 下行视频接收实现。
//
// SDK 回调 watch_video_receiver_w317_on_frame() 收到的 H264 帧先入队，
// 由 MMI 定时器回调在 MMI 线程里完成 H264 解码（VT_Init/Send_H264_Decoder）
// 并刷屏显示（VT_Display_YUV）。

#include "watch_video_receiver_w317.h"

#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "sci_types.h"
#include "os_api.h"
#include "h264_dec_vt.h"
#include "mmk_timer.h"

#define WATCH_TAG "[watch] "
#define WATCH_VIDEO_QUEUE_MAX 4
#define WATCH_VIDEO_DECODE_TASK_PRIORITY 67
#define WATCH_VIDEO_TIMER_PERIOD_MS 50

typedef struct {
  uint8_t *data;
  size_t size;
  uint32_t pts;
  int is_key_frame;
} watch_video_buffer_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* 待解码帧环形队列：on_frame（单生产者）写入，定时器回调（单消费者）取出。 */
static watch_video_buffer_t g_frames[WATCH_VIDEO_QUEUE_MAX];
static int g_head;
static int g_count;

static VT_YUV_FRAME_T g_yuv_frame;
static int g_decoder_started;
static int g_has_key_frame;
static int g_need_restart_decoder;
static int g_need_render;
static uint8 g_timer_id;
static int g_initialized;

static void watch_video_receiver_w317_recreate_yuv(int width, int height);
static void watch_video_receiver_w317_timer(uint8 timer_id, uint32 param);
static void watch_video_receiver_w317_decode_cb(VT_YUV_FRAME_T *p_yuv_frm,
                                                uint32 timestamp);
static void watch_video_receiver_w317_decode_error_cb(BOOLEAN b_exp_IVOP);

int watch_video_receiver_w317_init(void) {
  if (g_initialized) {
    return 0;
  }
  memset(&g_yuv_frame, 0, sizeof(g_yuv_frame));
  g_head = 0;
  g_count = 0;
  g_decoder_started = 0;
  g_has_key_frame = 0;
  g_need_restart_decoder = 0;
  g_need_render = 0;

  g_timer_id = MMK_CreateTimerCallbackEx(WATCH_VIDEO_TIMER_PERIOD_MS,
                                         watch_video_receiver_w317_timer, 0,
                                         TRUE, __FILE__, __LINE__);
  g_initialized = 1;
  SCI_TraceLow(WATCH_TAG "video receiver init, timer=%d\n", (int)g_timer_id);
  return 0;
}

void watch_video_receiver_w317_on_frame(const tc_iot_video_frame *frame) {
  if (!frame || !frame->data || frame->data_size == 0) {
    return;
  }
  pthread_mutex_lock(&g_lock);
  if (!g_initialized || g_count >= WATCH_VIDEO_QUEUE_MAX) {
    /* 未初始化或队列满时丢弃，避免解码队列被撑爆。 */
    pthread_mutex_unlock(&g_lock);
    return;
  }
  int slot = (g_head + g_count) % WATCH_VIDEO_QUEUE_MAX;
  watch_video_buffer_t *buf = &g_frames[slot];
  buf->data = (uint8_t *)malloc(frame->data_size);
  if (!buf->data) {
    pthread_mutex_unlock(&g_lock);
    return;
  }
  memcpy(buf->data, frame->data, frame->data_size);
  buf->size = frame->data_size;
  buf->pts = (uint32_t)frame->pts_ms;
  buf->is_key_frame = (frame->type == TC_IOT_VIDEO_FRAME_TYPE_IDR);
  ++g_count;
  pthread_mutex_unlock(&g_lock);
}

void watch_video_receiver_w317_deinit(void) {
  if (!g_initialized) {
    return;
  }
  g_initialized = 0;
  if (g_timer_id != 0) {
    MMK_StopTimer(g_timer_id);
    g_timer_id = 0;
  }

  pthread_mutex_lock(&g_lock);
  VT_Release_H264_Decoder();
  g_decoder_started = 0;
  for (int i = 0; i < WATCH_VIDEO_QUEUE_MAX; ++i) {
    free(g_frames[i].data);
    memset(&g_frames[i], 0, sizeof(g_frames[i]));
  }
  g_head = 0;
  g_count = 0;
  free(g_yuv_frame.yaddr);
  free(g_yuv_frame.uaddr);
  memset(&g_yuv_frame, 0, sizeof(g_yuv_frame));
  pthread_mutex_unlock(&g_lock);
  SCI_TraceLow(WATCH_TAG "video receiver deinit\n");
}

/* MMI 线程定时器回调：驱动解码初始化、喂流与刷屏。 */
static void watch_video_receiver_w317_timer(uint8 timer_id, uint32 param) {
  (void)timer_id;
  (void)param;

  pthread_mutex_lock(&g_lock);
  if (!g_initialized) {
    pthread_mutex_unlock(&g_lock);
    return;
  }

  if (g_need_restart_decoder) {
    VT_Release_H264_Decoder();
    g_has_key_frame = 0;
    g_decoder_started = 0;
    g_need_restart_decoder = 0;
  }

  if (!g_decoder_started) {
    VT_H264_DEC_PARAM_T dec_param;
    memset(&dec_param, 0, sizeof(dec_param));
    dec_param.callback = watch_video_receiver_w317_decode_cb;
    dec_param.error_callback = watch_video_receiver_w317_decode_error_cb;
    dec_param.i_task_priority = WATCH_VIDEO_DECODE_TASK_PRIORITY;
    if (VT_Init_H264_Decoder(&dec_param) != 0) {
      SCI_TraceLow(WATCH_TAG "init video decoder failed\n");
      VT_Release_H264_Decoder();
    } else {
      g_decoder_started = 1;
    }
  }

  /* 出队全部待解码帧；收到关键帧后才开始喂流。 */
  for (int n = 0; n < g_count; ++n) {
    watch_video_buffer_t *buf = &g_frames[g_head];
    if (buf->data && buf->is_key_frame) {
      g_has_key_frame = 1;
    }
    if (g_has_key_frame && buf->data && buf->size > 0) {
      (void)VT_Send_H264_Decoder(buf->data, (int)buf->size, buf->pts);
    }
    free(buf->data);
    memset(buf, 0, sizeof(*buf));
    g_head = (g_head + 1) % WATCH_VIDEO_QUEUE_MAX;
  }
  g_count = 0;

  if (g_need_render && g_yuv_frame.yaddr && g_yuv_frame.uaddr) {
    VT_Display_YUV(&g_yuv_frame, NULL, SCI_TRUE);
    g_need_render = 0;
  }

  pthread_mutex_unlock(&g_lock);
}

static void watch_video_receiver_w317_decode_cb(VT_YUV_FRAME_T *p_yuv_frm,
                                                uint32 timestamp) {
  (void)timestamp;
  pthread_mutex_lock(&g_lock);
  if (g_initialized && p_yuv_frm) {
    watch_video_receiver_w317_recreate_yuv((int)p_yuv_frm->width,
                                           (int)p_yuv_frm->height);
    memcpy(g_yuv_frame.yaddr, p_yuv_frm->yaddr,
           p_yuv_frm->width * p_yuv_frm->height);
    memcpy(g_yuv_frame.uaddr, p_yuv_frm->uaddr,
           p_yuv_frm->width * p_yuv_frm->height / 2);
    g_need_render = 1;
  }
  pthread_mutex_unlock(&g_lock);
}

static void watch_video_receiver_w317_decode_error_cb(BOOLEAN b_exp_IVOP) {
  (void)b_exp_IVOP;
  SCI_TraceLow(WATCH_TAG "video decode error\n");
  pthread_mutex_lock(&g_lock);
  g_need_restart_decoder = 1;
  pthread_mutex_unlock(&g_lock);
}

static void watch_video_receiver_w317_recreate_yuv(int width, int height) {
  VT_YUV_FRAME_T *yuv = &g_yuv_frame;
  if (yuv->yaddr && yuv->uaddr && (int)yuv->width == width &&
      (int)yuv->height == height) {
    return;
  }
  free(yuv->yaddr);
  free(yuv->uaddr);
  yuv->yaddr = (uint8_t *)malloc((size_t)width * (size_t)height);
  yuv->uaddr = (uint8_t *)malloc((size_t)width * (size_t)height / 2);
  yuv->width = (uint32)width;
  yuv->height = (uint32)height;
}
