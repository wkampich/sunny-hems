/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file services.c
 * @brief Implementation of cloud REST API parsers and telemetry publishers.
 */

#define _POSIX_C_SOURCE 200809L

#include "services.h"
#include "http_client.h"

#include <jansson.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../core/optimizer.h"
#include "../utils/datetime.h"
#include "../utils/log.h"

/**
 * @brief Safely replaces up to two literal `%s` placeholders in a URL template
 * without passing untrusted config strings to printf-family formatters.
 *
 * Percent-encoded sequences (e.g. `%20`, `%3A`) are copied verbatim.
 *
 * @return 0 on success, -1 if buffer is too small or template lacks two `%s`
 * tokens.
 */
static int format_two_param_url(char *out_buf, size_t out_len, const char *tmpl,
                                const char *p1, const char *p2) {
  if (!out_buf || out_len == 0 || !tmpl || !p1 || !p2) {
    return -1;
  }

  const char *first = strstr(tmpl, "%s");
  if (!first) {
    return -1;
  }
  const char *second = strstr(first + 2, "%s");
  if (!second) {
    return -1;
  }

  size_t seg1 = (size_t)(first - tmpl);
  size_t seg2 = (size_t)(second - (first + 2));
  size_t seg3 = strlen(second + 2);
  size_t p1_len = strlen(p1);
  size_t p2_len = strlen(p2);

  if (seg1 + p1_len + seg2 + p2_len + seg3 + 1 > out_len) {
    return -1;
  }

  char *dst = out_buf;
  memcpy(dst, tmpl, seg1);
  dst += seg1;
  memcpy(dst, p1, p1_len);
  dst += p1_len;
  memcpy(dst, first + 2, seg2);
  dst += seg2;
  memcpy(dst, p2, p2_len);
  dst += p2_len;
  memcpy(dst, second + 2, seg3);
  dst += seg3;
  *dst = '\0';
  return 0;
}

int hems_service_read_inverter_http(const hems_endpoints_t *ep,
                                    float *out_power_w, float out_flow_w[7]) {
  if (!ep || !ep->inverter_url_power || !out_power_w || !out_flow_w) {
    return -1;
  }

  char *buf = NULL;
  int bytes =
      hems_http_get(ep->inverter_url_power, ep->inverter_token, 5, false, &buf);
  if (bytes <= 0 || !buf) {
    free(buf);
    return -1;
  }

  json_error_t err;
  json_t *root = json_loads(buf, 0, &err);
  free(buf);

  if (!root) {
    LOGERR("JSON parse error in inverter flow response (line %d): %s", err.line,
           err.text);
    return -1;
  }

  json_t *site = json_object_get(
      json_object_get(json_object_get(root, "Body"), "Data"), "Site");
  if (!json_is_object(site)) {
    json_decref(root);
    return -1;
  }

  json_t *p_akku = json_object_get(site, "P_Akku");
  json_t *p_grid = json_object_get(site, "P_Grid");
  json_t *p_load = json_object_get(site, "P_Load");
  json_t *p_pv = json_object_get(site, "P_PV");

  if (!json_is_number(p_grid)) {
    LOGWRN("%s", "Inverter flow response missing numeric P_Grid");
    json_decref(root);
    return -1;
  }

  float akku = json_is_number(p_akku) ? (float)json_number_value(p_akku) : 0.0f;
  float grid = (float)json_number_value(p_grid);
  float load = json_is_number(p_load) ? (float)json_number_value(p_load) : 0.0f;
  float pv = json_is_number(p_pv) ? (float)json_number_value(p_pv) : 0.0f;

  out_flow_w[0] = (akku < 0.0f) ? -akku : 0.0f; /* charge */
  out_flow_w[1] = (akku >= 0.0f) ? akku : 0.0f; /* discharge */
  out_flow_w[2] = (grid < 0.0f) ? -grid : 0.0f; /* to grid */
  out_flow_w[3] = (grid >= 0.0f) ? grid : 0.0f; /* from grid */
  out_flow_w[4] = (load < 0.0f) ? -load : 0.0f; /* consumer */
  out_flow_w[5] = (load >= 0.0f) ? load : 0.0f; /* generator */
  out_flow_w[6] = pv;                           /* pv production */

  *out_power_w = grid;
  json_decref(root);
  return 0;
}

int hems_service_fetch_dayahead_rates(sqlite3 *db, time_t now,
                                      const hems_endpoints_t *ep,
                                      const hems_config_t *cfg) {
  if (!db || !ep || !ep->marketdata_url) {
    return -1;
  }

  struct tm tm_val;
  char start_ms[32], end_ms[32];

  /* Fetch full 48h horizon: Today 00:00 to Tomorrow 23:59 */
  localtime_r(&now, &tm_val);
  hems_shift_local_day(&tm_val, HEMS_DAY_TODAY, 0, 0, 0);
  hems_format_epoch_ms(start_ms, sizeof(start_ms), &tm_val);

  localtime_r(&now, &tm_val);
  hems_shift_local_day(&tm_val, HEMS_DAY_TOMORROW, 23, 59, 0);
  hems_format_epoch_ms(end_ms, sizeof(end_ms), &tm_val);

  char url[512];
  if (format_two_param_url(url, sizeof(url), ep->marketdata_url, start_ms,
                           end_ms) != 0) {
    LOGERR("%s",
           "Invalid marketdataUrl template (expected two %%s placeholders)");
    return -1;
  }

  char *buf = NULL;
  int bytes = hems_http_get(url, ep->marketdata_token, 5, true, &buf);
  if (bytes <= 0 || !buf) {
    free(buf);
    return -1;
  }

  json_error_t err;
  json_t *root = json_loads(buf, 0, &err);
  free(buf);

  if (!root) {
    LOGERR("JSON parse error in aWATTar rates (line %d): %s", err.line,
           err.text);
    return -1;
  }

  json_t *data = json_object_get(root, "data");
  if (!json_is_array(data)) {
    json_decref(root);
    return -1;
  }

  size_t len = json_array_size(data);
  sqlite3_stmt *stmt = NULL;
  const char *sql_upsert =
      "INSERT OR REPLACE INTO rate (slot, epoch_hour, date, day, hour, "
      "rate, produce, consume, buy, sell, average) "
      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, 0.0, 0.0, 1.0, 1.0, 0.0);";

  if (sqlite3_prepare_v2(db, sql_upsert, -1, &stmt, NULL) != SQLITE_OK) {
    json_decref(root);
    return -1;
  }

  for (size_t i = 0; i < len && i < 48; i++) {
    json_t *el = json_array_get(data, i);
    json_t *start_ts = json_object_get(el, "start_timestamp");
    json_t *price = json_object_get(el, "marketprice");

    if (json_is_number(start_ts) && json_is_number(price)) {
      time_t epoch = (time_t)(json_number_value(start_ts) / 1000.0);
      time_t aligned = hems_align_hour(epoch);
      size_t slot = hems_epoch_to_slot(aligned);
      int hour = hems_get_local_hour(aligned);
      double rate_val = json_number_value(price);

      struct tm slot_tm;
      localtime_r(&aligned, &slot_tm);
      char date_buf[32], slot_day[16];
      hems_format_datetime(date_buf, sizeof(date_buf), &slot_tm);
      hems_format_day(slot_day, sizeof(slot_day), &slot_tm);

      sqlite3_reset(stmt);
      sqlite3_bind_int(stmt, 1, (int)slot);
      sqlite3_bind_int64(stmt, 2, (sqlite3_int64)aligned);
      sqlite3_bind_text(stmt, 3, date_buf, -1, SQLITE_STATIC);
      sqlite3_bind_text(stmt, 4, slot_day, -1, SQLITE_STATIC);
      sqlite3_bind_int(stmt, 5, hour);
      sqlite3_bind_double(stmt, 6, rate_val);
      (void)sqlite3_step(stmt);
    }
  }

  sqlite3_finalize(stmt);
  json_decref(root);
  (void)cfg;
  return 0;
}

int hems_service_community_cb(int32_t max_power_w, int32_t bat_current_wh,
                              int32_t bat_feedin_wh, int32_t interval_min,
                              int32_t *out_discharge_energy_wh,
                              void *user_data) {
  const hems_endpoints_t *ep = (const hems_endpoints_t *)user_data;
  if (!ep || !ep->community_url || !out_discharge_energy_wh) {
    return -1;
  }

  *out_discharge_energy_wh = 0;

  json_t *root = json_object();
  if (!root) {
    return -1;
  }
  json_object_set_new(root, "maxFeedInPower", json_integer(max_power_w));
  json_object_set_new(root, "batteryCapacity", json_integer(bat_current_wh));
  json_object_set_new(root, "feedInCapacity", json_integer(bat_feedin_wh));
  json_object_set_new(root, "feedInInterval", json_integer(interval_min));

  char *body = json_dumps(root, JSON_COMPACT);
  json_decref(root);
  if (!body) {
    return -1;
  }

  char *resp = NULL;
  int res = hems_http_post(ep->community_url, ep->community_token,
                           HEMS_CTYPE_JSON, body, 5, true, &resp);
  free(body);

  if (res <= 0 || !resp) {
    free(resp);
    return -1;
  }

  json_error_t err;
  root = json_loads(resp, 0, &err);
  free(resp);

  if (!root) {
    return -1;
  }

  json_t *alloc = json_object_get(root, "allocation");
  json_t *dis_wh = json_object_get(alloc, "batteryDischargeWh");
  if (json_is_integer(dis_wh)) {
    *out_discharge_energy_wh = (int32_t)json_integer_value(dis_wh);
  }

  json_decref(root);
  return 0;
}

int hems_service_read_dhw_temps(const hems_endpoints_t *ep, float *out_actual_c,
                                float *out_setpoint_c) {
  if (!ep || !out_actual_c || !out_setpoint_c) {
    return -1;
  }
  *out_actual_c = -999.0f;
  *out_setpoint_c = -999.0f;

  if (ep->hass_url_temp_actual) {
    char *buf = NULL;
    int bytes =
        hems_http_get(ep->hass_url_temp_actual, ep->hass_token, 3, false, &buf);
    if (bytes > 0 && buf) {
      json_error_t err;
      json_t *root = json_loads(buf, 0, &err);
      if (root) {
        json_t *st = json_object_get(root, "state");
        if (json_is_string(st))
          *out_actual_c = (float)atof(json_string_value(st));
        else if (json_is_number(st))
          *out_actual_c = (float)json_number_value(st);
        json_decref(root);
      }
    }
    free(buf);
  }

  if (ep->hass_url_temp_setpoint) {
    char *buf = NULL;
    int bytes = hems_http_get(ep->hass_url_temp_setpoint, ep->hass_token, 3,
                              false, &buf);
    if (bytes > 0 && buf) {
      json_error_t err;
      json_t *root = json_loads(buf, 0, &err);
      if (root) {
        json_t *st = json_object_get(root, "state");
        if (json_is_string(st))
          *out_setpoint_c = (float)atof(json_string_value(st));
        else if (json_is_number(st))
          *out_setpoint_c = (float)json_number_value(st);
        json_decref(root);
      }
    }
    free(buf);
  }

  return 0;
}

int hems_service_write_dhw_setpoint(const hems_endpoints_t *ep,
                                    float setpoint_c) {
  if (!ep || !ep->hass_url_set_value) {
    return -1;
  }

  json_t *root = json_object();
  if (!root) {
    return -1;
  }
  json_object_set_new(
      root, "entity_id",
      json_string("number.luxtronik_gw_soll_temperatur_brauchwarmwasser"));
  json_object_set_new(root, "value", json_real((double)setpoint_c));

  char *body = json_dumps(root, JSON_COMPACT);
  json_decref(root);
  if (!body) {
    return -1;
  }

  char *resp = NULL;
  int res = hems_http_post(ep->hass_url_set_value, ep->hass_token,
                           HEMS_CTYPE_JSON, body, 5, false, &resp);
  free(body);
  free(resp);
  return (res >= 0) ? 0 : -1;
}

void hems_service_push_influx_power(const hems_endpoints_t *ep, float bat_soc,
                                    const float pv[4], float pwin_w,
                                    float pwout_w, float sun_wh,
                                    float fromgrid_wh, float togrid_wh,
                                    float rate) {
  if (!ep || !ep->influx_url || ep->influx_url[0] == '\0') {
    return;
  }

  char body[512];
  snprintf(body, sizeof(body),
           "sensors,device=Inverter,location=indoor "
           "bat=%.2f,pv1=%.2f,pv2=%.2f,pvsum=%.2f,pwin=%.2f,pwout=%.2f,sun=%."
           "2f,fromgrid=%.2f,"
           "togrid=%.2f,rate=%.2f\n",
           bat_soc, pv[0], pv[1], pv[0] + pv[1] + pv[2] + pv[3], pwin_w,
           pwout_w, sun_wh, fromgrid_wh, togrid_wh, rate);

  char *resp = NULL;
  (void)hems_http_post(ep->influx_url, ep->influx_token, HEMS_CTYPE_TEXT, body,
                       3, false, &resp);
  free(resp);
}

/**
 * @brief Pushes instantaneous power-flow readings [W] to InfluxDB as
 * `sensors,device=Flow`.
 */
void hems_service_push_influx_flow(const hems_endpoints_t *ep,
                                   const float flow_w[7]) {
  if (!ep || !ep->influx_url || ep->influx_url[0] == '\0' || !flow_w) {
    return;
  }

  char body[512];
  snprintf(body, sizeof(body),
           "sensors,device=Flow,location=indoor "
           "akku_charge=%.2f,akku_discharge=%.2f,grid_to=%.2f,grid_from=%.2f,"
           "load_consumer=%.2f,load_producer=%.2f,pv_production=%.2f\n",
           flow_w[0], flow_w[1], flow_w[2], flow_w[3], flow_w[4], flow_w[5],
           flow_w[6]);

  char *resp = NULL;
  (void)hems_http_post(ep->influx_url, ep->influx_token, HEMS_CTYPE_TEXT, body,
                       3, false, &resp);
  free(resp);
}

/**
 * @brief Pushes the completed hour's aggregated energy sums [Wh] to InfluxDB
 * as `sensors,device=PowerMeter`.
 */
void hems_service_push_influx_energy(const hems_endpoints_t *ep,
                                     float estimated_wh,
                                     const float flow_sums_wh[7]) {
  if (!ep || !ep->influx_url || ep->influx_url[0] == '\0' || !flow_sums_wh) {
    return;
  }

  char body[512];
  snprintf(body, sizeof(body),
           "sensors,device=PowerMeter,location=indoor "
           "akku_charge=%.2f,akku_discharge=%.2f,grid_to=%.2f,grid_from=%.2f,"
           "load_consumer=%.2f,load_generator=%.2f,pv_production=%.2f,"
           "pv_estimation=%.1f\n",
           /* charge, consumption and export are negative by convention */
           -fabsf(flow_sums_wh[0]), flow_sums_wh[1], -fabsf(flow_sums_wh[2]),
           flow_sums_wh[3], -fabsf(flow_sums_wh[4]), flow_sums_wh[5],
           flow_sums_wh[6], estimated_wh);

  char *resp = NULL;
  (void)hems_http_post(ep->influx_url, ep->influx_token, HEMS_CTYPE_TEXT, body,
                       3, false, &resp);
  free(resp);
}

/**
 * @brief Fetches Solcast PV forecasts and updates both `forecast` and the 48h
 * `rate` ring table.
 */
int hems_service_fetch_solcast(sqlite3 *db, const hems_endpoints_t *ep,
                               const hems_config_t *cfg) {
  if (!db || !ep || !ep->forecast_url || !cfg) {
    return -1;
  }

  char *buf = NULL;
  int bytes =
      hems_http_get(ep->forecast_url, ep->forecast_token, 5, true, &buf);
  if (bytes <= 0 || !buf) {
    free(buf);
    return -1;
  }

  json_error_t err;
  json_t *root = json_loads(buf, 0, &err);
  free(buf);

  if (!root) {
    LOGERR("JSON parse error in Solcast response (line %d): %s", err.line,
           err.text);
    return -1;
  }

  json_t *fcast = json_object_get(root, "forecasts");
  if (!json_is_array(fcast)) {
    LOGERR("%s", "Solcast JSON missing 'forecasts' array");
    json_decref(root);
    return -1;
  }

  if (sqlite3_exec(db, "BEGIN IMMEDIATE TRANSACTION;", NULL, NULL, NULL) !=
      SQLITE_OK) {
    json_decref(root);
    return -1;
  }

  (void)sqlite3_exec(db, "DELETE FROM forecast;", NULL, NULL, NULL);

  const char *sql_ins = "INSERT INTO forecast (date, day, hour, epoch, sun) "
                        "VALUES (?1, ?2, ?3, ?4, ?5);";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(db, sql_ins, -1, &stmt, NULL) != SQLITE_OK) {
    (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    json_decref(root);
    return -1;
  }

  size_t count = json_array_size(fcast);
  for (size_t i = 0; i < count; i++) {
    json_t *item = json_array_get(fcast, i);
    json_t *est = json_object_get(item, "pv_estimate");
    json_t *tp = json_object_get(item, "period_end");

    if (json_is_number(est) && json_is_string(tp)) {
      double sun_w = 1000.0 * json_number_value(est);
      time_t epoch = 0;

      if (hems_parse_iso8601_to_epoch(json_string_value(tp), &epoch) == 0) {
        struct tm slot_tm;
        localtime_r(&epoch, &slot_tm);
        char date_buf[HEMS_DATE_STR_LEN];
        char day_buf[HEMS_DAY_STR_LEN];
        hems_format_datetime(date_buf, sizeof(date_buf), &slot_tm);
        hems_format_day(day_buf, sizeof(day_buf), &slot_tm);

        sqlite3_reset(stmt);
        sqlite3_bind_text(stmt, 1, date_buf, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, day_buf, -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 3, slot_tm.tm_hour);
        sqlite3_bind_int64(stmt, 4, (sqlite3_int64)epoch);
        sqlite3_bind_double(stmt, 5, sun_w);
        (void)sqlite3_step(stmt);
      }
    }
  }
  sqlite3_finalize(stmt);

  /* Update `produce` in the 48h `rate` ring buffer using the configured
   * forecast weight */
  float weight = (float)cfg->forecast_weight / 100.0f;
  const char *sql_upd_rate = "UPDATE rate SET produce = COALESCE(("
                             "    SELECT AVG(sun) * ?1 FROM forecast "
                             "    WHERE forecast.day = rate.day AND "
                             "forecast.hour = rate.hour AND forecast.sun > 0"
                             "), 0.0);";

  if (sqlite3_prepare_v2(db, sql_upd_rate, -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_double(stmt, 1, (double)weight);
    (void)sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }

  (void)sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
  json_decref(root);
  return 0;
}

/**
 * @brief Fetches Geosphere global radiation and temperature across a full
 * 48-hour horizon.
 */
int hems_service_fetch_geosphere(sqlite3 *db, time_t now,
                                 const hems_endpoints_t *ep) {
  if (!db || !ep || !ep->geosphere_url) {
    return -1;
  }

  struct tm tm_val;
  char start_str[HEMS_DATE_STR_LEN];
  char end_str[HEMS_DATE_STR_LEN];

  /* Fetch full 48-hour rolling horizon: Today 00:00 to Tomorrow 23:00 */
  localtime_r(&now, &tm_val);
  hems_shift_local_day(&tm_val, HEMS_DAY_TODAY, 0, 0, 0);
  hems_format_datetime(start_str, sizeof(start_str), &tm_val);
  start_str[10] = 'T'; /* GeoSphere requires T delimiter */

  localtime_r(&now, &tm_val);
  hems_shift_local_day(&tm_val, HEMS_DAY_TOMORROW, 23, 0, 0);
  hems_format_datetime(end_str, sizeof(end_str), &tm_val);
  end_str[10] = 'T';

  char url[512];
  if (format_two_param_url(url, sizeof(url), ep->geosphere_url, start_str,
                           end_str) != 0) {
    LOGERR("%s",
           "Invalid geosphereUrl template (expected two %%s placeholders)");
    return -1;
  }

  char *buf = NULL;
  int bytes = hems_http_get(url, NULL, 5, true, &buf);
  if (bytes <= 0 || !buf) {
    free(buf);
    return -1;
  }

  json_error_t err;
  json_t *root = json_loads(buf, 0, &err);
  free(buf);

  if (!root) {
    LOGERR("JSON parse error in GeoSphere response (line %d): %s", err.line,
           err.text);
    return -1;
  }

  json_t *features = json_object_get(root, "features");
  if (!json_is_array(features) || json_array_size(features) == 0) {
    json_decref(root);
    return -1;
  }

  json_t *feature = json_array_get(features, 0);
  json_t *properties = json_object_get(feature, "properties");
  json_t *parameters = json_object_get(properties, "parameters");

  json_t *cglo = json_object_get(json_object_get(parameters, "cglo"), "data");
  json_t *tl = json_object_get(json_object_get(parameters, "tl"), "data");
  json_t *timestamps = json_object_get(root, "timestamps");

  if (!json_is_array(timestamps) || !json_is_array(cglo) ||
      !json_is_array(tl)) {
    LOGERR("%s", "GeoSphere JSON missing required data arrays");
    json_decref(root);
    return -1;
  }

  size_t count = json_array_size(timestamps);

  /* Using INSERT OR REPLACE to safely accumulate data without wiping the table
   */
  const char *sql_ins =
      "INSERT OR REPLACE INTO radiation (date, day, hour, epoch, grad, temp) "
      "VALUES (?1, ?2, ?3, ?4, ?5, ?6);";

  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(db, sql_ins, -1, &stmt, NULL) != SQLITE_OK) {
    json_decref(root);
    return -1;
  }

  if (sqlite3_exec(db, "BEGIN IMMEDIATE TRANSACTION;", NULL, NULL, NULL) !=
      SQLITE_OK) {
    sqlite3_finalize(stmt);
    json_decref(root);
    return -1;
  }

  for (size_t i = 0; i < count; i++) {
    json_t *ts_val = json_array_get(timestamps, i);
    json_t *cglo_val = json_array_get(cglo, i);
    json_t *tl_val = json_array_get(tl, i);

    if (json_is_string(ts_val) && json_is_number(cglo_val) &&
        json_is_number(tl_val)) {
      time_t epoch = 0;
      if (hems_parse_iso8601_to_epoch(json_string_value(ts_val), &epoch) == 0) {
        struct tm slot_tm;
        localtime_r(&epoch, &slot_tm);

        char date_buf[HEMS_DATE_STR_LEN];
        char day_buf[HEMS_DAY_STR_LEN];
        hems_format_datetime(date_buf, sizeof(date_buf), &slot_tm);
        hems_format_day(day_buf, sizeof(day_buf), &slot_tm);

        sqlite3_reset(stmt);
        sqlite3_bind_text(stmt, 1, date_buf, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, day_buf, -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 3, slot_tm.tm_hour);
        sqlite3_bind_int64(stmt, 4, (sqlite3_int64)epoch);
        sqlite3_bind_double(stmt, 5, json_number_value(cglo_val));
        sqlite3_bind_double(stmt, 6, json_number_value(tl_val));
        (void)sqlite3_step(stmt);
      }
    }
  }

  sqlite3_finalize(stmt);
  (void)sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
  json_decref(root);

  return 0;
}
