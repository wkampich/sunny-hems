/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file datetime.c
 * @brief Implementation of DST-safe date, epoch, and ISO-8601 utilities.
 */

#define _GNU_SOURCE

#include "datetime.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

size_t hems_format_datetime(char *out_buf, size_t len, struct tm *tm_ptr) {
  if (!out_buf || len < HEMS_DATE_STR_LEN || !tm_ptr) {
    return 0;
  }
  tm_ptr->tm_isdst = -1;
  (void)mktime(tm_ptr);
  return strftime(out_buf, len, "%Y-%m-%d %H:%M:%S", tm_ptr);
}

size_t hems_format_day(char *out_buf, size_t len, struct tm *tm_ptr) {
  if (!out_buf || len < HEMS_DAY_STR_LEN || !tm_ptr) {
    return 0;
  }
  tm_ptr->tm_isdst = -1;
  (void)mktime(tm_ptr);
  return strftime(out_buf, len, "%Y-%m-%d", tm_ptr);
}

size_t hems_format_epoch_ms(char *out_buf, size_t len, struct tm *tm_ptr) {
  if (!out_buf || len < HEMS_EPOCH_MS_STR_LEN || !tm_ptr) {
    return 0;
  }
  tm_ptr->tm_isdst = -1;
  time_t t = mktime(tm_ptr);
  if (t == (time_t)-1) {
    return 0;
  }
  return (size_t)snprintf(out_buf, len, "%lld000", (long long)t);
}

int hems_parse_iso8601_to_epoch(const char *iso_str, time_t *out_epoch) {
  if (!iso_str || !out_epoch) {
    return -1;
  }

  struct tm tm_val;
  memset(&tm_val, 0, sizeof(tm_val));
  tm_val.tm_isdst = -1;

  /* Try robust formats: "YYYY-MM-DDTHH:MM:SS", "YYYY-MM-DD HH:MM:SS",
   * "YYYY-MM-DDTHH:MM" */
  const char *p = NULL;
  if (strchr(iso_str, 'T') != NULL) {
    p = strptime(iso_str, "%Y-%m-%dT%H:%M:%S", &tm_val);
    if (!p) {
      memset(&tm_val, 0, sizeof(tm_val));
      tm_val.tm_isdst = -1;
      p = strptime(iso_str, "%Y-%m-%dT%H:%M", &tm_val);
    }
  } else {
    p = strptime(iso_str, "%Y-%m-%d %H:%M:%S", &tm_val);
    if (!p) {
      memset(&tm_val, 0, sizeof(tm_val));
      tm_val.tm_isdst = -1;
      p = strptime(iso_str, "%Y-%m-%d %H:%M", &tm_val);
    }
  }

  if (!p) {
    return -1;
  }

  /* Skip optional fractional seconds (e.g., ".0000000Z" from Solcast) */
  if (*p == '.') {
    p++;
    while (isdigit((unsigned char)*p)) {
      p++;
    }
  }

  time_t epoch = (time_t)-1;

  /* Explicit UTC designator ('Z' / 'z') */
  if (*p == 'Z' || *p == 'z') {
    tm_val.tm_isdst = 0;
    epoch = timegm(&tm_val);
  }
  /* Explicit numeric offset ('+HH:MM', '-HH:MM', '+HHMM', '-HHMM') */
  else if (*p == '+' || *p == '-') {
    int sign = (*p == '+') ? 1 : -1;
    int off_h = 0, off_m = 0;
    if (sscanf(p + 1, "%2d:%2d", &off_h, &off_m) == 2 ||
        sscanf(p + 1, "%2d%2d", &off_h, &off_m) == 2) {
      tm_val.tm_isdst = 0;
      epoch = timegm(&tm_val);
      if (epoch != (time_t)-1) {
        epoch -= (time_t)sign * ((time_t)off_h * 3600 + (time_t)off_m * 60);
      }
    } else {
      return -1;
    }
  }
  /* Naive local timestamp */
  else {
    tm_val.tm_isdst = -1;
    epoch = mktime(&tm_val);
  }

  if (epoch == (time_t)-1) {
    return -1;
  }

  *out_epoch = epoch;
  return 0;
}

int hems_get_local_hour(time_t epoch) {
  struct tm tm_val;
  localtime_r(&epoch, &tm_val);
  return tm_val.tm_hour;
}

int hems_get_local_minute(time_t epoch) {
  struct tm tm_val;
  localtime_r(&epoch, &tm_val);
  return tm_val.tm_min;
}

int hems_get_local_weekday(time_t epoch) {
  struct tm tm_val;
  localtime_r(&epoch, &tm_val);
  return tm_val.tm_wday;
}

time_t hems_shift_local_day(struct tm *tm_ptr, int day_offset, int hour,
                            int minute, int second) {
  if (!tm_ptr) {
    return (time_t)-1;
  }
  tm_ptr->tm_mday += day_offset;
  tm_ptr->tm_hour = hour;
  tm_ptr->tm_min = minute;
  tm_ptr->tm_sec = second;
  tm_ptr->tm_isdst = -1;
  return mktime(tm_ptr);
}
