// Copyright (c) 2026 Tencent. All rights reserved.
//
// W317 音视频采集 / 播放适配实现。
//
// 上行音频：通过 MMI 音频服务（MMISRVAUD_TYPE_VOIP，16 kHz 单声道）采集 PCM，
//           封成 tc_iot_audio_frame 后经 push_audio 交给 SDK。
// 下行音频：SDK 回调 watch_media_source_w317_playout_audio() 写入播放环形缓冲，
//           由音频服务的下行回调解码/播放（此处为 PCM 透传）。
// 上行视频：通过 VT H264 编码器（VT_Init/Start_H264_Encoder）采集并编码，
//           在编码回调里封成 tc_iot_video_frame 后经 push_video 交给 SDK。
//

#include "watch_media_source_w317.h"

#include <stdlib.h>
#include <string.h>

#include "sci_types.h"
#include "os_api.h"
#include "mmisrvaud_api.h"
#include "mmisrvmgr.h"
#include "h264_enc_vt.h"

#include "watch/platform.h"

#define WATCH_TAG "[watch] "

#define WATCH_AUDIO_SAMPLE_RATE 16000
#define WATCH_AUDIO_BYTES_PER_SAMPLE 2
#define WATCH_AUDIO_FRAME_MS 20
#define WATCH_AUDIO_FRAME_BYTES \
  (WATCH_AUDIO_SAMPLE_RATE * WATCH_AUDIO_BYTES_PER_SAMPLE * WATCH_AUDIO_FRAME_MS / 1000)
#define WATCH_PLAYOUT_RING_BYTES (WATCH_AUDIO_FRAME_BYTES * 8)

#define WATCH_VIDEO_WIDTH 240
#define WATCH_VIDEO_HEIGHT 240

/* ------------------------------------------------------------------ */
/* 播放环形缓冲：音频服务下行回调（单消费者）从里取，SDK 播放回调（单生产者）往里写。 */
/* 单生产者单消费者，仅用 volatile 下标，无锁即可。                        */
/* ------------------------------------------------------------------ */
typedef struct {
  uint8_t data[WATCH_PLAYOUT_RING_BYTES];
  volatile uint32_t read_index;
  volatile uint32_t write_index;
} watch_playout_ring_t;

static watch_playout_ring_t g_playout_ring;

static void watch_playout_ring_reset(void) {
  g_playout_ring.read_index = 0;
  g_playout_ring.write_index = 0;
}

static uint32_t watch_playout_ring_available(void) {
  uint32_t r = g_playout_ring.read_index;
  uint32_t w = g_playout_ring.write_index;
  return (w >= r) ? (w - r) : (WATCH_PLAYOUT_RING_BYTES - r + w);
}

static uint32_t watch_playout_ring_read(uint8_t *dst, uint32_t want) {
  uint32_t avail = watch_playout_ring_available();
  uint32_t n = (want < avail) ? want : avail;
  for (uint32_t i = 0; i < n; ++i) {
    dst[i] = g_playout_ring.data[g_playout_ring.read_index];
    g_playout_ring.read_index =
        (g_playout_ring.read_index + 1) % WATCH_PLAYOUT_RING_BYTES;
  }
  return n;
}

static void watch_playout_ring_write(const uint8_t *src, uint32_t len) {
  for (uint32_t i = 0; i < len; ++i) {
    g_playout_ring.data[g_playout_ring.write_index] = src[i];
    g_playout_ring.write_index =
        (g_playout_ring.write_index + 1) % WATCH_PLAYOUT_RING_BYTES;
    /* 满时覆盖最旧数据，避免音频时延无限增大。 */
    if (g_playout_ring.write_index == g_playout_ring.read_index) {
      g_playout_ring.read_index =
          (g_playout_ring.read_index + 1) % WATCH_PLAYOUT_RING_BYTES;
    }
  }
}

/* ------------------------------------------------------------------ */
/* 采集上下文：由 start 保存，供音频 / 视频回调向上推送。                */
/* ------------------------------------------------------------------ */
static watch_iot_push_audio_callback g_push_audio;
static watch_iot_push_video_callback g_push_video;
static void *g_push_user_data;

static MMISRV_HANDLE_T g_audio_handle;
static int g_audio_started;
static int g_video_started;

/* ----------------------------- 音频 ------------------------------- */

static BOOLEAN watch_w317_audio_notify(MMISRV_HANDLE_T handle,
                                       MMISRVMGR_NOTIFY_PARAM_T *param) {
  (void)handle;
  (void)param;
  return TRUE;
}

/* 下行：音频服务请求播放数据，从环形缓冲取远端音频，不足部分补静音。 */
static void watch_w317_audio_playout_cb(uint16 *pDest, uint32 *puiLength,
                                        void *param) {
  (void)param;
  uint32_t want = *puiLength;
  uint32_t got = watch_playout_ring_read((uint8_t *)pDest, want);
  if (got < want) {
    memset((uint8_t *)pDest + got, 0, want - got);
  }
}

/* 上行：音频服务采集到 16 kHz 单声道 PCM，封成 tc_iot_audio_frame 推给 SDK。 */
static void watch_w317_audio_capture_cb(uint16 *pSrc, uint32 uiLength,
                                        void *param) {
  (void)param;
  if (!g_push_audio || !pSrc || uiLength == 0) {
    return;
  }
  tc_iot_audio_frame frame;
  memset(&frame, 0, sizeof(frame));
  frame.codec = TC_IOT_AUDIO_CODEC_PCM;
  frame.sample_rate = TC_IOT_AUDIO_SAMPLE_RATE_16000;
  frame.channels = TC_IOT_AUDIO_CHANNEL_MONO;
  frame.frame_duration_ms =
      uiLength * 1000 / (WATCH_AUDIO_SAMPLE_RATE * WATCH_AUDIO_BYTES_PER_SAMPLE);
  frame.data = (uint8_t *)pSrc;
  frame.data_size = uiLength;
  frame.pts_ms = watch_platform_now_ms();
  (void)g_push_audio(&frame, g_push_user_data);
}

static int watch_w317_audio_start(void) {
  MMISRVMGR_SERVICE_REQ_T req;
  memset(&req, 0, sizeof(req));
  req.ind_data = 0;
  req.pri = MMISRVAUD_PRI_NORMAL;
  req.notify = watch_w317_audio_notify;

  MMISRVAUD_TYPE_T audio_srv;
  memset(&audio_srv, 0, sizeof(audio_srv));
  audio_srv.info.type = MMISRVAUD_TYPE_VOIP;
  audio_srv.info.voip.downlink_data_samplerate = WATCH_AUDIO_SAMPLE_RATE;
  audio_srv.info.voip.downlink_data_callback = watch_w317_audio_playout_cb;
  audio_srv.info.voip.uplink_data_callback = watch_w317_audio_capture_cb;
  audio_srv.info.voip.downlink_user_param = NULL;
  audio_srv.info.voip.uplink_user_param = NULL;
  audio_srv.all_support_route =
      MMISRVAUD_ROUTE_BLUETOOTH | MMISRVAUD_ROUTE_SPEAKER;
  audio_srv.volume = 1;

  g_audio_handle = MMISRVMGR_Request(STR_SRV_AUD_NAME, &req, &audio_srv);
  if (INVALID_HANDLE == g_audio_handle) {
    SCI_TraceLow(WATCH_TAG "start audio device failed\n");
    g_audio_handle = 0;
    return -1;
  }
  if (MMISRVAUD_RET_OK != MMISRVAUD_Play(g_audio_handle, 0)) {
    SCI_TraceLow(WATCH_TAG "start audio play failed\n");
    MMISRVMGR_Free(g_audio_handle);
    g_audio_handle = 0;
    return -1;
  }
  watch_playout_ring_reset();
  SCI_TraceLow(WATCH_TAG "start audio device success\n");
  return 0;
}

static void watch_w317_audio_stop(void) {
  if (g_audio_handle != 0) {
    MMISRVMGR_Free(g_audio_handle);
    g_audio_handle = 0;
  }
  watch_playout_ring_reset();
  SCI_TraceLow(WATCH_TAG "stop audio device\n");
}

/* ----------------------------- 视频 ------------------------------- */

/* type 0：I 帧，1：P 帧（见 h264_enc_vt.h）。 */
static void watch_w317_video_frame_cb(uint8 *p_buffer, uint32 len, uint32 type,
                                      uint32 timestamp) {
  if (!g_push_video || !p_buffer || len == 0) {
    return;
  }
  tc_iot_video_frame frame;
  memset(&frame, 0, sizeof(frame));
  frame.codec = TC_IOT_VIDEO_CODEC_H264;
  frame.type = (type == 0) ? TC_IOT_VIDEO_FRAME_TYPE_IDR
                           : TC_IOT_VIDEO_FRAME_TYPE_P;
  frame.rotation = TC_IOT_VIDEO_ROTATION_0;
  frame.width = WATCH_VIDEO_WIDTH;
  frame.height = WATCH_VIDEO_HEIGHT;
  frame.data = (uint8_t *)p_buffer;
  frame.data_size = len;
  frame.pts_ms = timestamp;
  (void)g_push_video(&frame, g_push_user_data);
}

static int watch_w317_video_start(void) {
  VT_ENC_PARAM_T vt_enc_param;
  memset(&vt_enc_param, 0, sizeof(vt_enc_param));

  vt_enc_param.vt_preview_param.disp_rect.dx = 88;
  vt_enc_param.vt_preview_param.disp_rect.dy = 96;
  vt_enc_param.vt_preview_param.target_rect.dx = 96;
  vt_enc_param.vt_preview_param.target_rect.dy = 88;
  vt_enc_param.vt_preview_param.b_preview_displayed = FALSE;
  vt_enc_param.vt_preview_param.cam_sensor_id = DCAMERA_IMG_SENSOR_SUB;

  vt_enc_param.vt_h264_enc_param.i_width = WATCH_VIDEO_WIDTH;
  vt_enc_param.vt_h264_enc_param.i_height = WATCH_VIDEO_HEIGHT;
  vt_enc_param.vt_h264_enc_param.i_frame_rate = 10;
  vt_enc_param.vt_h264_enc_param.i_frame_rate_base = 1;
  vt_enc_param.vt_h264_enc_param.v_quality_level = 1;
  vt_enc_param.vt_h264_enc_param.i_target_bitrate = 300 * 1000;
  vt_enc_param.vt_h264_enc_param.i_task_priority = 67;
  vt_enc_param.vt_h264_enc_param.callback = watch_w317_video_frame_cb;

  if (SCI_ERROR == VT_Init_H264_Encoder(&vt_enc_param)) {
    SCI_TraceLow(WATCH_TAG "init video encoder failed\n");
    return -1;
  }
  if (SCI_ERROR == VT_Start_H264_Encoder()) {
    SCI_TraceLow(WATCH_TAG "start video encoder failed\n");
    VT_Release_H264_Encoder();
    return -1;
  }
  SCI_TraceLow(WATCH_TAG "start video encoder success\n");
  return 0;
}

static void watch_w317_video_stop(void) {
  VT_Stop_H264_Encoder();
  VT_Release_H264_Encoder();
  SCI_TraceLow(WATCH_TAG "stop video encoder\n");
}

/* --------------------------- 输入接口 ----------------------------- */

static void watch_w317_input_stop(void *user_data);

static int watch_w317_input_start(const watch_call_option_t *option,
                                  watch_iot_push_audio_callback push_audio,
                                  watch_iot_push_video_callback push_video,
                                  void *push_user_data, void *user_data) {
  (void)user_data;
  if (!option) {
    return -1;
  }

  g_push_audio = push_audio;
  g_push_video = push_video;
  g_push_user_data = push_user_data;

  int need_audio =
      (option->media_content == WATCH_MEDIA_AUDIO ||
       option->media_content == WATCH_MEDIA_AUDIO_VIDEO);
  int need_video =
      (option->media_content == WATCH_MEDIA_VIDEO ||
       option->media_content == WATCH_MEDIA_AUDIO_VIDEO);

  if (need_audio && !g_audio_started) {
    if (watch_w317_audio_start() != 0) {
      goto fail;
    }
    g_audio_started = 1;
  }
  if (need_video && !g_video_started) {
    if (watch_w317_video_start() != 0) {
      goto fail;
    }
    g_video_started = 1;
  }
  return 0;

fail:
  watch_w317_input_stop(user_data);
  return -1;
}

static void watch_w317_input_stop(void *user_data) {
  (void)user_data;
  if (g_video_started) {
    watch_w317_video_stop();
    g_video_started = 0;
  }
  if (g_audio_started) {
    watch_w317_audio_stop();
    g_audio_started = 0;
  }
  g_push_audio = NULL;
  g_push_video = NULL;
  g_push_user_data = NULL;
}

int watch_media_source_w317_create(watch_iot_media_input_t *input) {
  if (!input) {
    return -1;
  }
  memset(input, 0, sizeof(*input));
  input->start = watch_w317_input_start;
  input->stop = watch_w317_input_stop;
  return 0;
}

/* 接收远端音频帧并交给 W317 扬声器播放（当前仅支持 PCM 下行透传）。 */
void watch_media_source_w317_playout_audio(const tc_iot_audio_frame *frame) {
  if (!frame || !frame->data || frame->data_size == 0) {
    return;
  }
  if (frame->codec != TC_IOT_AUDIO_CODEC_PCM) {
    SCI_TraceLow(WATCH_TAG "ignore non-pcm downlink audio codec=%d\n",
                 (int)frame->codec);
    return;
  }
  watch_playout_ring_write(frame->data, (uint32_t)frame->data_size);
}
