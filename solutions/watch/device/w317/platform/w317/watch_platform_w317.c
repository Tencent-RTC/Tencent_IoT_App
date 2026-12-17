// Copyright (c) 2026 Tencent. All rights reserved.
//
// W317 系统平台层：单调时钟与任务延时。
//
// 使用基线 POSIX 层（external/libc）提供的 CLOCK_MONOTONIC 与 nanosleep，
// 单调时钟不受墙上时间回拨影响，用于信令超时与自动接听计时。

#include "watch/platform.h"

#include <time.h>

uint64_t watch_platform_now_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

void watch_platform_sleep_ms(uint32_t milliseconds) {
  struct timespec ts;
  ts.tv_sec = (time_t)(milliseconds / 1000);
  ts.tv_nsec = (long)(milliseconds % 1000) * 1000000L;
  /* 被信号打断时继续睡完剩余时间。 */
  while (nanosleep(&ts, &ts) != 0) {
  }
}

/* xtc HAL 层（libtc_iot_sdk.a 的 HAL_Timer_xtc.o 里 HAL_GetTimeMs 等）通过
 * gettimeofday_c 取墙上时间；基线 libc 提供同签名的 posix_gettimeofday_c，这里做名字对接。 */
int gettimeofday_c(struct timeval *tv, void *zone) {
  return posix_gettimeofday_c(tv, zone);
}
