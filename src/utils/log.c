/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file    log.c
 * @brief   Implementation of ISO 8601 timestamp formatting and logging state
 * globals.
 */

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <string.h>
#include <time.h>

/**
 * @brief Returns a formatted ISO-8601 local timestamp with nanosecond
 * precision.
 *
 * @return Pointer to static formatted timestamp string.
 */
char *log_time(void) {
  char tz_buf[16] = "+0000";
  static char ret[64] = {0};
  struct timespec tv = {0, 0};
  struct tm tm_val;

  clock_gettime(CLOCK_REALTIME, &tv);
  if (!localtime_r(&tv.tv_sec, &tm_val)) {
    snprintf(ret, sizeof(ret), "1970-01-01T00:00:00.000000000+00:00");
    return ret;
  }

  if (strftime(tz_buf, sizeof(tz_buf), "%z", &tm_val) != 5) {
    memcpy(tz_buf, "+0000", 6);
  }

  size_t len = strftime(ret, sizeof(ret), "%Y-%m-%dT%H:%M:%S.", &tm_val);
  if (len > 0 && len < sizeof(ret)) {
    snprintf(ret + len, sizeof(ret) - len, "%09ld%c%c%c:%c%c", tv.tv_nsec,
             tz_buf[0], tz_buf[1], tz_buf[2], tz_buf[3], tz_buf[4]);
  }

  return ret;
}
