/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file hems_control_cgi.c
 * @brief CGI handler for Sunny HEMS manual overrides.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <jansson.h>
#include <math.h>
#include <sqlite3.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Matches the path used in your Docker container */
#define DEFAULT_DB_PATH "/home/data/solar.sqlite"
#define HEMS_CGI_MAX_BODY_LEN 4096L
#define HEMS_CGI_MAX_POWER_W 30000
#define HEMS_CGI_MAX_DUR_MIN 1440 /* 24 hours */

static const char *http_reason(int status) {
  switch (status) {
  case 200:
    return "OK";
  case 400:
    return "Bad Request";
  case 405:
    return "Method Not Allowed";
  case 411:
    return "Length Required";
  case 413:
    return "Payload Too Large";
  case 500:
    return "Internal Server Error";
  default:
    return "Error";
  }
}

/**
 * @brief Sends an HTTP JSON response and terminates process execution.
 *
 * Flushes `stdout` to ensure the FastCGI proxy correctly captures the header
 * and body without triggering a 502 Bad Gateway error.
 *
 * @param status HTTP status code (e.g., 200, 400, 405, 500).
 * @param msg Descriptive static status message string.
 */
static void send_response(int status, const char *msg) {
  printf("Status: %d %s\r\n", status, http_reason(status));
  printf("Content-Type: application/json\r\n\r\n");
  printf("{\"status\": %d, \"message\": \"%s\"}\n", status, msg);
  fflush(stdout);
  exit(0);
}

static bool is_valid_mode(const char *mode) {
  if (!mode) {
    return false;
  }
  return strcmp(mode, "auto") == 0 || strcmp(mode, "hold_soc") == 0 ||
         strcmp(mode, "force_charge") == 0 ||
         strcmp(mode, "force_discharge") == 0;
}

static bool json_extract_int(const json_t *val, long *out_val) {
  if (!val || !out_val) {
    return false;
  }
  if (json_is_integer(val)) {
    *out_val = (long)json_integer_value(val);
    return true;
  }
  if (json_is_real(val)) {
    double d = json_real_value(val);
    if (!isfinite(d) || d < -1e9 || d > 1e9) {
      return false;
    }
    *out_val = lround(d);
    return true;
  }
  return false;
}

/**
 * @brief CGI entry point for processing manual override commands via HTTP POST.
 *
 * Validates the request method, reads the JSON payload from standard input,
 * validates mode/power/duration bounds, calculates expiration timestamps, and
 * persists the override state into SQLite with a 5-second busy timeout.
 *
 * @return int Always exits via `send_response()` or returns 0 on success.
 */
int main(void) {
  /* 1. Validate HTTP Method */
  const char *method = getenv("REQUEST_METHOD");
  if (!method || strcmp(method, "POST") != 0) {
    send_response(405, "Method Not Allowed. Use POST.");
  }

  /* 2. Read & Validate Content Length */
  const char *len_str = getenv("CONTENT_LENGTH");
  if (!len_str || len_str[0] == '\0') {
    send_response(411, "Length Required");
  }

  errno = 0;
  char *endptr = NULL;
  long content_len = strtol(len_str, &endptr, 10);
  if (errno != 0 || endptr == len_str || *endptr != '\0' || content_len <= 0) {
    send_response(400, "Invalid content length");
  }
  if (content_len > HEMS_CGI_MAX_BODY_LEN) {
    send_response(413, "Payload too large");
  }

  /* 3. Read Body */
  size_t body_len = (size_t)content_len;
  char *body = malloc(body_len + 1);
  if (!body) {
    send_response(500, "Memory allocation failed");
  }

  if (fread(body, 1, body_len, stdin) != body_len) {
    free(body);
    send_response(400, "Failed to read body");
  }
  body[body_len] = '\0';

  /* 4. Parse & Validate JSON Payload */
  json_error_t err;
  json_t *root = json_loads(body, 0, &err);
  free(body);

  if (!root || !json_is_object(root)) {
    if (root) {
      json_decref(root);
    }
    send_response(400, "Invalid JSON payload");
  }

  const char *mode = "auto";
  long power_w = 0;
  long dur_min = 60;

  json_t *j_mode = json_object_get(root, "mode");
  if (j_mode) {
    if (!json_is_string(j_mode)) {
      json_decref(root);
      send_response(400, "Invalid mode type");
    }
    mode = json_string_value(j_mode);
  }
  if (!is_valid_mode(mode)) {
    json_decref(root);
    send_response(400, "Unsupported override mode");
  }

  json_t *j_pow = json_object_get(root, "power_w");
  if (j_pow) {
    if (!json_extract_int(j_pow, &power_w) || power_w < 0 ||
        power_w > HEMS_CGI_MAX_POWER_W) {
      json_decref(root);
      send_response(400, "Invalid power_w (must be 0..30000)");
    }
  }

  json_t *j_dur = json_object_get(root, "duration_min");
  if (j_dur) {
    if (!json_extract_int(j_dur, &dur_min) || dur_min < 1 ||
        dur_min > HEMS_CGI_MAX_DUR_MIN) {
      json_decref(root);
      send_response(400, "Invalid duration_min (must be 1..1440)");
    }
  }

  if (strcmp(mode, "auto") == 0 || strcmp(mode, "hold_soc") == 0) {
    power_w = 0;
  }

  /* 5. Calculate Expiration Epoch (overflow-safe) */
  time_t now = time(NULL);
  time_t expires =
      (strcmp(mode, "auto") == 0) ? 0 : (now + ((time_t)dur_min * 60));

  /* 6. Write to SQLite */
  sqlite3 *db = NULL;
  if (sqlite3_open(DEFAULT_DB_PATH, &db) != SQLITE_OK) {
    if (db) {
      sqlite3_close(db);
    }
    json_decref(root);
    send_response(500, "Database connection failed");
  }

  /* Wait up to 5s if the main daemon is currently writing */
  sqlite3_busy_timeout(db, 5000);

  sqlite3_stmt *col_stmt = NULL;
  bool has_pending_col = false;
  if (sqlite3_prepare_v2(db,
                         "SELECT COUNT(*) FROM pragma_table_info('override') "
                         "WHERE name='pending';",
                         -1, &col_stmt, NULL) == SQLITE_OK) {
    if (sqlite3_step(col_stmt) == SQLITE_ROW) {
      has_pending_col = (sqlite3_column_int(col_stmt, 0) > 0);
    }
    sqlite3_finalize(col_stmt);
  }
  if (!has_pending_col) {
    (void)sqlite3_exec(
        db,
        "ALTER TABLE override ADD COLUMN pending INTEGER NOT NULL DEFAULT 0;",
        NULL, NULL, NULL);
  }

  const char *sql = "INSERT OR REPLACE INTO override (id, mode, power_w, "
                    "expires_epoch, pending) "
                    "VALUES (1, ?1, ?2, ?3, 1);";
  sqlite3_stmt *stmt = NULL;

  if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    sqlite3_close(db);
    json_decref(root);
    send_response(500, "Failed to prepare statement");
  }

  sqlite3_bind_text(stmt, 1, mode, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(stmt, 2, (int)power_w);
  sqlite3_bind_int64(stmt, 3, (sqlite3_int64)expires);

  if (sqlite3_step(stmt) != SQLITE_DONE) {
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    json_decref(root);
    send_response(500, "Failed to write override to database");
  }

  sqlite3_finalize(stmt);
  sqlite3_close(db);
  json_decref(root);

  send_response(200, "Override applied successfully");
  return 0;
}
