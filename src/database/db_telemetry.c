/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file db_telemetry.c
 * @brief Minute-level telemetry persistence and 48h ring-buffer schema
 * management.
 */

#define _POSIX_C_SOURCE 200809L

#include <sqlite3.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../core/optimizer.h"
#include "../model/hems_types.h"
#include "../utils/datetime.h"

/**
 * @brief Ensures ring-buffer and telemetry tables exist with WAL crash-safety
 * enabled.
 *
 * Safe to call on every cron startup or container entrypoint initialization.
 */
int hems_db_init_schema(sqlite3 *db) {
  const char *ddl =
      "PRAGMA journal_mode=WAL;"
      "PRAGMA synchronous=NORMAL;"
      "CREATE TABLE IF NOT EXISTS rate ("
      "    slot       INTEGER PRIMARY KEY CHECK (slot >= 0 AND slot < 48),"
      "    epoch_hour INTEGER NOT NULL,"
      "    date       TEXT,"
      "    day        TEXT,"
      "    hour       INTEGER,"
      "    rate       REAL,"
      "    produce    REAL,"
      "    consume    REAL,"
      "    buy        REAL,"
      "    sell       REAL,"
      "    average    REAL"
      ");"
      "CREATE TABLE IF NOT EXISTS control ("
      "    slot              INTEGER PRIMARY KEY CHECK (slot >= 0 AND slot < "
      "48),"
      "    epoch_hour        INTEGER NOT NULL,"
      "    day               TEXT,"
      "    hour              INTEGER,"
      "    StorCtl_Mod       INTEGER,"
      "    OutWRte           INTEGER,"
      "    InWRte            INTEGER,"
      "    InOutWRte_RvrtTms INTEGER,"
      "    rate              REAL,"
      "    saved             REAL"
      ");"
      "CREATE TABLE IF NOT EXISTS grid_guard ("
      "    id               INTEGER PRIMARY KEY CHECK (id = 1),"
      "    hold_active      INTEGER NOT NULL DEFAULT 0,"
      "    hold_until_epoch INTEGER NOT NULL DEFAULT 0"
      ");"
      "CREATE TABLE IF NOT EXISTS peak ("
      "    id    INTEGER PRIMARY KEY,"
      "    hfrom INTEGER,"
      "    hto   INTEGER"
      ");"
      "CREATE TABLE IF NOT EXISTS override ("
      "    id            INTEGER PRIMARY KEY CHECK (id = 1),"
      "    mode          TEXT NOT NULL DEFAULT 'auto',"
      "    power_w       INTEGER NOT NULL DEFAULT 0,"
      "    expires_epoch INTEGER NOT NULL DEFAULT 0,"
      "    pending       INTEGER NOT NULL DEFAULT 0"
      ");"
      "CREATE TABLE IF NOT EXISTS energy ("
      "    date           TEXT PRIMARY KEY,"
      "    day            TEXT,"
      "    hour           INTEGER,"
      "    estimated      REAL,"
      "    produced       REAL,"
      "    import         REAL,"
      "    export         REAL,"
      "    rate           REAL,"
      "    akku_charge    REAL,"
      "    akku_discharge REAL,"
      "    grid_to        REAL,"
      "    grid_from      REAL,"
      "    load_consumer  REAL,"
      "    load_generator REAL,"
      "    pv_production  REAL,"
      "    weekday        INTEGER,"
      "    grad           REAL,"
      "    temp           REAL"
      ");"
      "CREATE TABLE IF NOT EXISTS power ("
      "    date     TEXT PRIMARY KEY,"
      "    day      TEXT,"
      "    hour     INTEGER,"
      "    epoch    INTEGER,"
      "    bat      REAL,"
      "    pv1      REAL,"
      "    pv2      REAL,"
      "    pvsum    REAL,"
      "    pwin     REAL,"
      "    pwout    REAL,"
      "    sun      REAL,"
      "    fromgrid REAL,"
      "    togrid   REAL,"
      "    rate     REAL"
      ");"
      "CREATE INDEX IF NOT EXISTS idx_power_epoch ON power(epoch);"
      "CREATE TABLE IF NOT EXISTS flow ("
      "    date           TEXT PRIMARY KEY,"
      "    day            TEXT,"
      "    hour           INTEGER,"
      "    epoch          INTEGER,"
      "    akku_charge    REAL,"
      "    akku_discharge REAL,"
      "    grid_to        REAL,"
      "    grid_from      REAL,"
      "    load_consumer  REAL,"
      "    load_generator REAL,"
      "    pv_production  REAL"
      ");"
      "CREATE INDEX IF NOT EXISTS idx_flow_epoch ON flow(epoch);"
      "CREATE TABLE IF NOT EXISTS forecast ("
      "    date  TEXT PRIMARY KEY,"
      "    day   TEXT,"
      "    hour  INTEGER,"
      "    epoch INTEGER,"
      "    sun   REAL"
      ");"
      "CREATE TABLE IF NOT EXISTS radiation ("
      "    date  TEXT PRIMARY KEY,"
      "    day   TEXT,"
      "    hour  INTEGER,"
      "    epoch INTEGER,"
      "    grad  REAL,"
      "    temp  REAL"
      ");";

  int rc = sqlite3_exec(db, ddl, NULL, NULL, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }

  const char *ddl_ext =
      "CREATE TABLE IF NOT EXISTS demand_guard ("
      "    id                 INTEGER PRIMARY KEY CHECK (id = 1),"
      "    bucket_start_epoch INTEGER NOT NULL DEFAULT 0,"
      "    last_sample_epoch  INTEGER NOT NULL DEFAULT 0,"
      "    grid_import_ws     REAL    NOT NULL DEFAULT 0.0,"
      "    shave_active       INTEGER NOT NULL DEFAULT 0,"
      "    demand_debt_wh     REAL    NOT NULL DEFAULT 0.0"
      ");"
      "INSERT OR IGNORE INTO demand_guard (id) VALUES (1);"
      "CREATE TABLE IF NOT EXISTS dispatch_log ("
      "    epoch               INTEGER PRIMARY KEY,"
      "    date                TEXT NOT NULL,"
      "    slot                INTEGER NOT NULL,"
      "    is_peak             INTEGER NOT NULL,"
      "    mode_reason         TEXT NOT NULL,"
      "    stor_ctl_mod        INTEGER NOT NULL,"
      "    out_w_rte           INTEGER NOT NULL,"
      "    in_w_rte            INTEGER NOT NULL,"
      "    rvrt_tms            INTEGER NOT NULL,"
      "    rate                REAL,"
      "    avg_peak_rate       REAL,"
      "    max_profitable_rate REAL,"
      "    shifted_load_wh     REAL,"
      "    cur_demand_wh       REAL,"
      "    bat_soc_pct         REAL,"
      "    bat_netto_wh        REAL,"
      "    saved_wh            REAL,"
      "    ac_grid_w           REAL,"
      "    pv_w                REAL,"
      "    pred_pv_w           REAL,"
      "    pred_cons_w         REAL,"
      "    avg15_grid_w        REAL,"
      "    demand_debt_wh      REAL"
      ");"
      "CREATE INDEX IF NOT EXISTS idx_dispatch_log_date ON "
      "dispatch_log(date);";

  rc = sqlite3_exec(db, ddl_ext, NULL, NULL, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }

  sqlite3_stmt *stmt = NULL;
  bool has_pending = false;
  if (sqlite3_prepare_v2(db,
                         "SELECT COUNT(*) FROM pragma_table_info('override') "
                         "WHERE name='pending';",
                         -1, &stmt, NULL) == SQLITE_OK) {
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      has_pending = (sqlite3_column_int(stmt, 0) > 0);
    }
    sqlite3_finalize(stmt);
  }
  if (!has_pending) {
    rc = sqlite3_exec(
        db,
        "ALTER TABLE override ADD COLUMN pending INTEGER NOT NULL DEFAULT 0;",
        NULL, NULL, NULL);
  }

  return rc;
}

int hems_db_get_grid_guard(sqlite3 *db, bool *out_hold_active,
                           time_t *out_hold_until) {
  if (!db || !out_hold_active || !out_hold_until) {
    return -1;
  }

  *out_hold_active = false;
  *out_hold_until = 0;

  const char *sql =
      "SELECT hold_active, hold_until_epoch FROM grid_guard WHERE id = 1;";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    return -1;
  }

  if (sqlite3_step(stmt) == SQLITE_ROW) {
    *out_hold_active = (sqlite3_column_int(stmt, 0) != 0);
    *out_hold_until = (time_t)sqlite3_column_int64(stmt, 1);
  }

  sqlite3_finalize(stmt);
  return 0;
}

/**
 * @brief Persists 1-minute power and flow samples in a single atomic
 * transaction.
 *
 * Replaces the separate `db_query_int()`, `db_write_power()`, and
 * `db_write_flow()` calls in `get_power()` so only one disk fsync occurs per
 * minute.
 *
 * @param db       Open SQLite database handle.
 * @param pwr_date Formatted timestamp string ("YYYY-MM-DD HH:MM:SS").
 * @param pwr_day  Formatted date string ("YYYY-MM-DD").
 * @param hour     Local hour (0..23).
 * @param now      Current UTC epoch timestamp.
 * @param bat_soc  Battery SoC [%].
 * @param pv       Array of 4 MPPT string DC power readings [W].
 * @param ac_pwr_w Grid meter AC power [W] (+import, -export).
 * @param flow_w   Instantaneous power flow readings [W] from inverter REST API.
 * @return 0 on success, SQLite error code on failure.
 */
int hems_db_persist_minute_telemetry(sqlite3 *db, const char *pwr_date,
                                     const char *pwr_day, int32_t hour,
                                     time_t now, float bat_soc,
                                     const float pv[4], float ac_pwr_w,
                                     const float flow_w[7]) {
  int rc = sqlite3_exec(db, "BEGIN IMMEDIATE TRANSACTION;", NULL, NULL, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }

  sqlite3_stmt *stmt = NULL;
  time_t last_epoch_power = 0;
  time_t last_epoch_flow = 0;
  float cur_rate = 0.0f;

  /* 1. Read last power epoch */
  if (sqlite3_prepare_v2(db,
                         "SELECT epoch FROM power ORDER BY epoch DESC LIMIT 1;",
                         -1, &stmt, NULL) == SQLITE_OK) {
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      last_epoch_power = (time_t)sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
  }

  /* 2. Read last flow epoch */
  if (sqlite3_prepare_v2(db,
                         "SELECT epoch FROM flow ORDER BY epoch DESC LIMIT 1;",
                         -1, &stmt, NULL) == SQLITE_OK) {
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      last_epoch_flow = (time_t)sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
  }

  /* 3. Read current slot rate from 48h ring table */
  size_t cur_slot = hems_epoch_to_slot(now);
  if (sqlite3_prepare_v2(db, "SELECT rate FROM rate WHERE slot = ?1;", -1,
                         &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_int(stmt, 1, (int)cur_slot);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      cur_rate = (float)sqlite3_column_double(stmt, 0);
    }
    sqlite3_finalize(stmt);
  }

  /* 4. Compute integrated Wh deltas since last cron tick */
  float pvsum = pv[0] + pv[1] + pv[2] + pv[3];
  float sun_wh = 0.0f, pwin_w = 0.0f, pwout_w = 0.0f, fromgrid_wh = 0.0f,
        togrid_wh = 0.0f;

  if (last_epoch_power > 0 && now > last_epoch_power) {
    float dt_hours = (float)(now - last_epoch_power) / 3600.0f;
    sun_wh = pvsum * dt_hours;
    if (ac_pwr_w < 0.0f) {
      pwout_w = -ac_pwr_w;
      togrid_wh = pwout_w * dt_hours;
    } else {
      pwin_w = ac_pwr_w;
      fromgrid_wh = pwin_w * dt_hours;
    }
  }

  /* 5. Insert into `power` */
  const char *sql_ins_power =
      "INSERT INTO power (date, day, hour, epoch, bat, pv1, pv2, pvsum, "
      "pwin, pwout, sun, fromgrid, togrid, rate) "
      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14);";

  rc = sqlite3_prepare_v2(db, sql_ins_power, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    goto rollback;
  }
  sqlite3_bind_text(stmt, 1, pwr_date, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, pwr_day, -1, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 3, hour);
  sqlite3_bind_int64(stmt, 4, (sqlite3_int64)now);
  sqlite3_bind_double(stmt, 5, bat_soc);
  sqlite3_bind_double(stmt, 6, pv[0]);
  sqlite3_bind_double(stmt, 7, pv[1]);
  sqlite3_bind_double(stmt, 8, pvsum);
  sqlite3_bind_double(stmt, 9, pwin_w);
  sqlite3_bind_double(stmt, 10, pwout_w);
  sqlite3_bind_double(stmt, 11, sun_wh);
  sqlite3_bind_double(stmt, 12, fromgrid_wh);
  sqlite3_bind_double(stmt, 13, togrid_wh);
  sqlite3_bind_double(stmt, 14, cur_rate);

  if (sqlite3_step(stmt) != SQLITE_DONE) {
    sqlite3_finalize(stmt);
    rc = SQLITE_ERROR;
    goto rollback;
  }
  sqlite3_finalize(stmt);

  /* 6. Insert into `flow` */
  float dt_flow_h = (last_epoch_flow > 0 && now > last_epoch_flow)
                        ? ((float)(now - last_epoch_flow) / 3600.0f)
                        : 0.0f;

  const char *sql_ins_flow =
      "INSERT INTO flow (date, day, hour, epoch, akku_charge, "
      "akku_discharge, "
      "grid_to, grid_from, load_consumer, load_generator, pv_production) "
      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11);";

  rc = sqlite3_prepare_v2(db, sql_ins_flow, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    goto rollback;
  }
  sqlite3_bind_text(stmt, 1, pwr_date, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, pwr_day, -1, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 3, hour);
  sqlite3_bind_int64(stmt, 4, (sqlite3_int64)now);
  for (int i = 0; i < 7; i++) {
    float val_wh = flow_w[i] * dt_flow_h;
    if ((i == 0 || i == 2 || i == 4) && val_wh > 0.0f) {
      val_wh = -val_wh;
    }
    sqlite3_bind_double(stmt, 5 + i, (double)val_wh);
  }

  if (sqlite3_step(stmt) != SQLITE_DONE) {
    sqlite3_finalize(stmt);
    rc = SQLITE_ERROR;
    goto rollback;
  }
  sqlite3_finalize(stmt);

  /* 7. Rolling 48h retention prune (replaces destructive midnight DELETE FROM
   * power) */
  time_t cutoff = now - (48 * 3600);
  if (sqlite3_prepare_v2(db, "DELETE FROM power WHERE epoch < ?1;", -1, &stmt,
                         NULL) == SQLITE_OK) {
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)cutoff);
    (void)sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }
  if (sqlite3_prepare_v2(db, "DELETE FROM flow WHERE epoch < ?1;", -1, &stmt,
                         NULL) == SQLITE_OK) {
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)cutoff);
    (void)sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }

  return sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);

rollback:
  (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
  return rc;
}

/**
 * @brief Checks if the current hour's control slot in SQLite is missing or
 * stale.
 *
 * Ensures that if the container was rebooting at 00:00, the very next 1-minute
 * cron tick detects the stale epoch and regenerates the dispatch schedule.
 */
bool hems_db_is_schedule_stale(sqlite3 *db, time_t now_epoch) {
  time_t aligned = hems_align_hour(now_epoch);
  size_t slot = hems_epoch_to_slot(aligned);
  sqlite3_stmt *stmt = NULL;
  bool stale = true;

  const char *sql = "SELECT epoch_hour FROM control WHERE slot = ?1;";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_int(stmt, 1, (int)slot);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      time_t stored_epoch = (time_t)sqlite3_column_int64(stmt, 0);
      if (stored_epoch == aligned) {
        stale = false;
      }
    }
    sqlite3_finalize(stmt);
  }
  return stale;
}

/**
 * @brief Retrieves the persisted `hems_dispatch_t` record for the current hour
 * slot.
 */
int hems_db_get_active_dispatch(sqlite3 *db, time_t now_epoch,
                                hems_dispatch_t *out_dispatch) {
  if (!db || !out_dispatch) {
    return -1;
  }

  memset(out_dispatch, 0, sizeof(*out_dispatch));
  time_t aligned = hems_align_hour(now_epoch);
  size_t slot = hems_epoch_to_slot(aligned);

  const char *sql = "SELECT epoch_hour, hour, StorCtl_Mod, OutWRte, InWRte, "
                    "       InOutWRte_RvrtTms, rate, saved "
                    "FROM control WHERE slot = ?1;";

  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    return -1;
  }

  sqlite3_bind_int(stmt, 1, (int)slot);

  int rc = -1;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    out_dispatch->epoch_hour = (time_t)sqlite3_column_int64(stmt, 0);
    out_dispatch->local_hour = sqlite3_column_int(stmt, 1);
    out_dispatch->stor_ctl_mod = (hems_ctl_mode_t)sqlite3_column_int(stmt, 2);
    out_dispatch->out_w_rte = (int16_t)sqlite3_column_int(stmt, 3);
    out_dispatch->in_w_rte = (int16_t)sqlite3_column_int(stmt, 4);
    out_dispatch->rvrt_tms = (uint16_t)sqlite3_column_int(stmt, 5);
    out_dispatch->rate = (float)sqlite3_column_double(stmt, 6);
    out_dispatch->saved_wh = sqlite3_column_double(stmt, 7);
    rc = 0;
  }

  sqlite3_finalize(stmt);
  return rc;
}

/**
 * @brief Aggregates the completed previous hour's `power`, `flow`, `forecast`,
 * and `radiation` records into the long-term `energy` history table.
 */
int hems_db_rollup_hourly_energy(sqlite3 *db, time_t completed_epoch,
                                 float *out_est_wh, float out_flow_sums_wh[7]) {
  if (!db) {
    return SQLITE_MISUSE;
  }

  time_t start_epoch = hems_align_hour(completed_epoch);
  time_t end_epoch = start_epoch + 3600;

  struct tm comp_tm;
  localtime_r(&start_epoch, &comp_tm);
  int hour = comp_tm.tm_hour;
  int weekday = comp_tm.tm_wday;

  char day_str[HEMS_DAY_STR_LEN];
  hems_format_day(day_str, sizeof(day_str), &comp_tm);

  time_t now = time(NULL);
  struct tm now_tm;
  localtime_r(&now, &now_tm);
  char now_date_str[HEMS_DATE_STR_LEN];
  hems_format_datetime(now_date_str, sizeof(now_date_str), &now_tm);

  float produced = 0.0f, import_wh = 0.0f, export_wh = 0.0f, rate = 0.0f;
  float estimated = 0.0f, grad = 0.0f, temp = 0.0f;
  float flow_sums[7] = {0.0f};

  sqlite3_stmt *stmt = NULL;

  /* 1. Aggregate power table over [start_epoch, end_epoch) */
  const char *sql_pwr =
      "SELECT SUM(sun), SUM(fromgrid), SUM(togrid), AVG(rate) "
      "FROM power WHERE epoch >= ?1 AND epoch < ?2;";

  if (sqlite3_prepare_v2(db, sql_pwr, -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)start_epoch);
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)end_epoch);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      produced = (float)sqlite3_column_double(stmt, 0);
      import_wh = (float)sqlite3_column_double(stmt, 1);
      export_wh = (float)sqlite3_column_double(stmt, 2);
      rate = (float)sqlite3_column_double(stmt, 3);
    }
    sqlite3_finalize(stmt);
  }

  /* 2. Aggregate flow table over [start_epoch, end_epoch) */
  const char *sql_flow =
      "SELECT SUM(akku_charge), SUM(akku_discharge), SUM(grid_to), "
      "SUM(grid_from), "
      "       SUM(load_consumer), SUM(load_generator), SUM(pv_production) "
      "FROM flow WHERE epoch >= ?1 AND epoch < ?2;";

  if (sqlite3_prepare_v2(db, sql_flow, -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)start_epoch);
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)end_epoch);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      for (int i = 0; i < 7; i++) {
        flow_sums[i] = (float)sqlite3_column_double(stmt, i);
      }
    }
    sqlite3_finalize(stmt);
  }

  /* 3. Query solar forecast for the completed hour (with fallback to the latest
   * available day) */
  const char *sql_fcast =
      "SELECT SUM(sun), MIN(epoch), MAX(epoch) "
      "FROM forecast "
      "WHERE day = COALESCE("
      "  (SELECT MAX(day) FROM forecast WHERE day = ?1 AND hour = ?2), "
      "  (SELECT MAX(day) FROM forecast WHERE hour = ?2)"
      ") AND hour = ?2;";

  if (sqlite3_prepare_v2(db, sql_fcast, -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, day_str, -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 2, hour);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      float power = (float)sqlite3_column_double(stmt, 0);
      float min_epoch = (float)sqlite3_column_double(stmt, 1);
      float max_epoch = (float)sqlite3_column_double(stmt, 2);
      if (max_epoch > min_epoch) {
        estimated = power * (max_epoch - min_epoch) / 3600.0f;
      } else {
        estimated = power;
      }
    }
    sqlite3_finalize(stmt);
  }

  /* 4. Query radiation & temperature for the completed hour */
  const char *sql_rad =
      "SELECT grad, temp FROM radiation WHERE day = ?1 AND hour = ?2;";

  if (sqlite3_prepare_v2(db, sql_rad, -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, day_str, -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 2, hour);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      grad = (float)sqlite3_column_double(stmt, 0);
      temp = (float)sqlite3_column_double(stmt, 1);
    }
    sqlite3_finalize(stmt);
  }

  /* 5. Insert aggregated record into `energy` */
  const char *sql_ins =
      "INSERT INTO energy "
      "(date, day, hour, estimated, produced, import, export, rate, "
      " akku_charge, akku_discharge, grid_to, grid_from, "
      " load_consumer, load_generator, pv_production, grad, temp, weekday) "
      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, "
      "?15, ?16, ?17, ?18);";

  int rc = sqlite3_prepare_v2(db, sql_ins, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }

  sqlite3_bind_text(stmt, 1, now_date_str, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, day_str, -1, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 3, hour);
  sqlite3_bind_double(stmt, 4, (double)estimated);
  sqlite3_bind_double(stmt, 5, (double)produced);
  sqlite3_bind_double(stmt, 6, (double)import_wh);
  sqlite3_bind_double(stmt, 7, (double)export_wh);
  sqlite3_bind_double(stmt, 8, (double)rate);
  for (int i = 0; i < 7; i++) {
    sqlite3_bind_double(stmt, 9 + i, (double)flow_sums[i]);
  }
  sqlite3_bind_double(stmt, 16, (double)grad);
  sqlite3_bind_double(stmt, 17, (double)temp);
  sqlite3_bind_int(stmt, 18, weekday);

  rc = (sqlite3_step(stmt) == SQLITE_DONE) ? SQLITE_OK : SQLITE_ERROR;
  sqlite3_finalize(stmt);

  if (out_est_wh) {
    *out_est_wh = estimated;
  }
  if (out_flow_sums_wh) {
    memcpy(out_flow_sums_wh, flow_sums, sizeof(flow_sums));
  }

  return rc;
}