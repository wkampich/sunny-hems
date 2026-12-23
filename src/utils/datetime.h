/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file datetime.h
 * @brief DST-safe date, localtime, epoch, and ISO-8601 formatting utilities.
 */

#ifndef HEMS_DATETIME_H
#define HEMS_DATETIME_H

#include <stddef.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Buffer size for full datetime string "YYYY-MM-DD HH:MM:SS\0" (20+
 * bytes). */
#define HEMS_DATE_STR_LEN 32

/** @brief Buffer size for day string "YYYY-MM-DD\0" (11+ bytes). */
#define HEMS_DAY_STR_LEN 16

/** @brief Buffer size for millisecond epoch string (16+ bytes). */
#define HEMS_EPOCH_MS_STR_LEN 24

/** @brief Day offset constants for relative date calculations. */
#define HEMS_DAY_YESTERDAY (-1)
#define HEMS_DAY_TODAY 0
#define HEMS_DAY_TOMORROW 1

/**
 * @brief Formats a `struct tm` as `"YYYY-MM-DD HH:MM:SS"`.
 *
 * @param out_buf Output buffer (at least `HEMS_DATE_STR_LEN` bytes).
 * @param len     Size of `out_buf`.
 * @param tm_ptr  Pointer to broken-down local time structure.
 * @return Number of bytes written (excluding null terminator), or 0 on error.
 */
size_t hems_format_datetime(char *out_buf, size_t len, struct tm *tm_ptr);

/**
 * @brief Formats a `struct tm` as `"YYYY-MM-DD"`.
 *
 * @param out_buf Output buffer (at least `HEMS_DAY_STR_LEN` bytes).
 * @param len     Size of `out_buf`.
 * @param tm_ptr  Pointer to broken-down local time structure.
 * @return Number of bytes written, or 0 on error.
 */
size_t hems_format_day(char *out_buf, size_t len, struct tm *tm_ptr);

/**
 * @brief Formats a `struct tm` into a millisecond Unix epoch string
 * (`"%s000"`).
 *
 * Used for building aWATTar day-ahead market query URLs.
 *
 * @param out_buf Output buffer (at least `HEMS_EPOCH_MS_STR_LEN` bytes).
 * @param len     Size of `out_buf`.
 * @param tm_ptr  Pointer to broken-down time structure.
 * @return Number of bytes written, or 0 on error.
 */
size_t hems_format_epoch_ms(char *out_buf, size_t len, struct tm *tm_ptr);

/**
 * @brief Parses an ISO-8601 timestamp (`"YYYY-MM-DDTHH:MM..."` or `"YYYY-MM-DD
 * HH:MM:SS"`) into a Unix `time_t` epoch without mutating the source string.
 *
 * Sets `tm_isdst = -1` prior to calling `mktime()` (or uses `timegm()` when a
 * trailing `'Z'` UTC designator is present, such as in Solcast & GeoSphere
 * responses).
 *
 * @param iso_str   Null-terminated ISO-8601 string.
 * @param out_epoch Output Unix timestamp in seconds.
 * @return 0 on success, -1 on parse failure.
 */
int hems_parse_iso8601_to_epoch(const char *iso_str, time_t *out_epoch);

/**
 * @brief Returns the local clock hour (`0..23`) for a given Unix epoch.
 */
int hems_get_local_hour(time_t epoch);

/**
 * @brief Returns the local clock minute (`0..59`) for a given Unix epoch.
 */
int hems_get_local_minute(time_t epoch);

/**
 * @brief Returns the local weekday (`0` = Sunday .. `6` = Saturday) for a given
 * Unix epoch.
 */
int hems_get_local_weekday(time_t epoch);

/**
 * @brief Shifts a `struct tm` by `day_offset` days and normalizes via
 * `mktime()` with `tm_isdst = -1`.
 *
 * @param tm_ptr     Pointer to broken-down time struct to modify in-place.
 * @param day_offset Number of days to add (e.g., `HEMS_DAY_TOMORROW`).
 * @param hour       Target local hour (`0..23`).
 * @param minute     Target local minute (`0..59`).
 * @param second     Target local second (`0..59`).
 * @return Normalized `time_t` epoch.
 */
time_t hems_shift_local_day(struct tm *tm_ptr, int day_offset, int hour,
                            int minute, int second);

#ifdef __cplusplus
}
#endif

#endif /* HEMS_DATETIME_H */