/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file db_bridge.c
 * @brief Loading and persistence bridge between SQLite3 and HEMS RAM state.
 */

#define _POSIX_C_SOURCE 200809L

#include <sqlite3.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../core/optimizer.h"
#include "../model/hems_types.h"

/**
 * @brief Opens a SQLite connection configured with WAL journaling and a 5s busy
 * timeout.
 *
 * @param db_path Path to SQLite database file.
 * @param out_db  Output SQLite handle.
 * @return 0 on success, SQLite error code on failure.
 */
int hems_db_open(const char *db_path, sqlite3 **out_db) {
  if (!db_path || !out_db) {
    return SQLITE_MISUSE;
  }

  int rc = sqlite3_open_v2(db_path, out_db,
                           SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }

  sqlite3_busy_timeout(*out_db, 5000);
  (void)sqlite3_exec(*out_db,
                     "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;",
                     NULL, NULL, NULL);
  return SQLITE_OK;
}

/**
 * @brief Bulk-loads the 48-hour rate/forecast window, historical loads, and
 * latest telemetry.
 *
 * Executes at most 4 sequential read queries over a single open connection.
 *
 * @param db         Open SQLite handle.
 * @param base_epoch Hour-aligned start epoch of the 48h window.
 * @param cfg        Active system configuration.
 * @param state      Output HEMS state (populates `ring` and existing
 * `schedule.saved_wh`).
 * @param history    Output historical load buckets (may be NULL if not needed).
 * @param out_pv_w   Optional pointer to receive latest PV power from `power`
 * table.
 * @return 0 on success, SQLite error code on failure.
 */
int hems_db_load_bulk(sqlite3 *db, time_t base_epoch, const hems_config_t *cfg,
                      hems_state_t *state, hems_load_history_t *history,
                      float *out_pv_w) {
  if (!db || !cfg || !state) {
    return SQLITE_MISUSE;
  }

  memset(state, 0, sizeof(*state));
  int rc = SQLITE_OK;
  sqlite3_stmt *stmt = NULL;

  /* 1. Bulk-load 48-hour circular rate & forecast buffer */
  const char *sql_rates =
      "SELECT slot, epoch_hour, date, hour, rate, produce, consume, buy, "
      "sell, average "
      "FROM rate ORDER BY epoch_hour ASC LIMIT 48;";

  rc = sqlite3_prepare_v2(db, sql_rates, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }

  size_t row_idx = 0;
  while (sqlite3_step(stmt) == SQLITE_ROW && row_idx < HEMS_BUFFER_SIZE) {
    int32_t db_slot = sqlite3_column_int(stmt, 0);
    time_t slot_epoch = (time_t)sqlite3_column_int64(stmt, 1);
    const char *date_str = (const char *)sqlite3_column_text(stmt, 2);
    int32_t local_hour = sqlite3_column_int(stmt, 3);
    int32_t weekday = 0;

    if (slot_epoch > 0) {
      slot_epoch = hems_align_hour(slot_epoch);
      struct tm tm_val;
      if (localtime_r(&slot_epoch, &tm_val) != NULL) {
        local_hour = tm_val.tm_hour;
        weekday = tm_val.tm_wday;
      }
    } else if (date_str && strlen(date_str) >= 10) {
      /* Fallback if epoch_hour was not populated */
      struct tm tm_val;
      memset(&tm_val, 0, sizeof(tm_val));
      if (sscanf(date_str, "%d-%d-%d", &tm_val.tm_year, &tm_val.tm_mon,
                 &tm_val.tm_mday) == 3) {
        tm_val.tm_year -= 1900;
        tm_val.tm_mon -= 1;
        tm_val.tm_hour = local_hour;
        tm_val.tm_isdst = -1;
        time_t parsed = mktime(&tm_val);
        if (parsed != (time_t)-1) {
          slot_epoch = hems_align_hour(parsed);
          weekday = tm_val.tm_wday;
        }
      }
    } else {
      slot_epoch = base_epoch + ((time_t)row_idx * 3600);
    }

    size_t idx =
        (slot_epoch > 0)
            ? hems_epoch_to_slot(slot_epoch)
            : (size_t)((db_slot >= 0 && db_slot < (int32_t)HEMS_BUFFER_SIZE)
                           ? db_slot
                           : (int32_t)row_idx);

    hems_slot_t *slot = &state->ring[idx];
    slot->epoch_hour = slot_epoch;
    slot->local_hour = local_hour;
    slot->weekday = weekday;
    slot->valid = true;
    slot->rate = (float)sqlite3_column_double(stmt, 4);
    slot->produce = (float)sqlite3_column_double(stmt, 5);
    slot->consume = (float)sqlite3_column_double(stmt, 6);
    slot->buy = (float)sqlite3_column_double(stmt, 7);
    slot->sell = (float)sqlite3_column_double(stmt, 8);
    slot->average = (float)sqlite3_column_double(stmt, 9);
    row_idx++;
  }
  sqlite3_finalize(stmt);

  /* 2. Bulk-load existing 48h `control` schedule & `saved` battery values */
  const char *sql_ctrl =
      "SELECT slot, epoch_hour, hour, StorCtl_Mod, OutWRte, InWRte, "
      "InOutWRte_RvrtTms, rate, saved "
      "FROM control ORDER BY epoch_hour ASC LIMIT 48;";

  rc = sqlite3_prepare_v2(db, sql_ctrl, -1, &stmt, NULL);
  if (rc == SQLITE_OK) {
    while (sqlite3_step(stmt) == SQLITE_ROW) {
      int32_t db_slot = sqlite3_column_int(stmt, 0);
      time_t ctrl_epoch = (time_t)sqlite3_column_int64(stmt, 1);
      int32_t h = sqlite3_column_int(stmt, 2);

      size_t idx =
          (ctrl_epoch > 0)
              ? hems_epoch_to_slot(ctrl_epoch)
              : (size_t)((db_slot >= 0 && db_slot < (int32_t)HEMS_BUFFER_SIZE)
                             ? db_slot
                             : 0);

      /* Only load if it matches the active ring slot's epoch (or if ring
       * slot is uninitialized) */
      if (!state->ring[idx].valid ||
          state->ring[idx].epoch_hour == ctrl_epoch) {
        state->schedule[idx].epoch_hour = ctrl_epoch;
        state->schedule[idx].local_hour = h;
        state->schedule[idx].stor_ctl_mod =
            (hems_ctl_mode_t)sqlite3_column_int(stmt, 3);
        state->schedule[idx].out_w_rte = (int16_t)sqlite3_column_int(stmt, 4);
        state->schedule[idx].in_w_rte = (int16_t)sqlite3_column_int(stmt, 5);
        state->schedule[idx].rvrt_tms = (uint16_t)sqlite3_column_int(stmt, 6);
        state->schedule[idx].rate = (float)sqlite3_column_double(stmt, 7);
        state->schedule[idx].saved_wh = sqlite3_column_double(stmt, 8);
      }
    }
    sqlite3_finalize(stmt);
  }

  /* 3. Optionally load latest PV power from `power` table */
  if (out_pv_w) {
    *out_pv_w = 0.0f;
    const char *sql_pwr = "SELECT pvsum FROM power ORDER BY date DESC LIMIT 1;";
    if (sqlite3_prepare_v2(db, sql_pwr, -1, &stmt, NULL) == SQLITE_OK) {
      if (sqlite3_step(stmt) == SQLITE_ROW) {
        *out_pv_w = (float)sqlite3_column_double(stmt, 0);
      }
      sqlite3_finalize(stmt);
    }
  }

  /* 4. Optionally bulk-load historical consumption buckets into RAM */
  if (history) {
    memset(history, 0, sizeof(*history));
    const char *sql_hist = "SELECT weekday, hour, load_consumer "
                           "FROM energy "
                           "WHERE load_consumer < 0 AND load_consumer > ?1 "
                           "ORDER BY date DESC;";

    if (sqlite3_prepare_v2(db, sql_hist, -1, &stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_int(stmt, 1, cfg->max_energy);
      while (sqlite3_step(stmt) == SQLITE_ROW) {
        int32_t wd = sqlite3_column_int(stmt, 0);
        int32_t hr = sqlite3_column_int(stmt, 1);
        float load = (float)sqlite3_column_double(stmt, 2);

        if (wd >= 0 && wd < 7 && hr >= 0 && hr < 24) {
          uint8_t c = history->count[wd][hr];
          if (c < HEMS_MAX_HISTORY_DEPTH) {
            history->samples[wd][hr][c] = load;
            history->count[wd][hr] = c + 1;
          }
        }
      }
      sqlite3_finalize(stmt);
    }
  }

  /* 5. Load persisted max-grid Hold-SoC oscillation guard state */
  const char *sql_guard =
      "SELECT hold_active, hold_until_epoch FROM grid_guard WHERE id = 1;";
  if (sqlite3_prepare_v2(db, sql_guard, -1, &stmt, NULL) == SQLITE_OK) {
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      state->grid_hold_active = (sqlite3_column_int(stmt, 0) != 0);
      state->grid_hold_until_epoch = (time_t)sqlite3_column_int64(stmt, 1);
    }
    sqlite3_finalize(stmt);
  }

  /* 6. Load persisted 15-minute demand guard state */
  const char *sql_dg =
      "SELECT bucket_start_epoch, last_sample_epoch, grid_import_ws, "
      "shave_active, demand_debt_wh FROM demand_guard WHERE id = 1;";
  if (sqlite3_prepare_v2(db, sql_dg, -1, &stmt, NULL) == SQLITE_OK) {
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      state->demand_guard.bucket_start_epoch =
          (time_t)sqlite3_column_int64(stmt, 0);
      state->demand_guard.last_sample_epoch =
          (time_t)sqlite3_column_int64(stmt, 1);
      state->demand_guard.grid_import_ws = sqlite3_column_double(stmt, 2);
      state->demand_guard.shave_active = (sqlite3_column_int(stmt, 3) != 0);
      state->demand_guard.demand_debt_wh =
          (float)sqlite3_column_double(stmt, 4);
    }
    sqlite3_finalize(stmt);
  }

  return SQLITE_OK;
}

/**
 * @brief Atomically persists the computed peak periods and 48h dispatch
 * schedule to SQLite.
 *
 * Wraps all `DELETE` / `INSERT` / `UPDATE` operations inside a single
 * `BEGIN IMMEDIATE TRANSACTION ... COMMIT` block so concurrent readers never
 * observe an empty or partially written `control` or `peak` table.
 *
 * @param db           Open SQLite handle.
 * @param state        Computed HEMS state.
 * @param base_epoch   Start epoch of the planning run.
 * @param horizon_len  Number of hours to persist (up to 48 for full horizon, or
 * 1 for single-slot update).
 * @param replace_all  If true, replaces entire `control` table across the
 * horizon; else updates active slot.
 * @return 0 on success, SQLite error code on failure.
 */
int hems_db_save_schedule_atomic(sqlite3 *db, const hems_state_t *state,
                                 time_t base_epoch, size_t limit,
                                 bool full_rebuild) {
  if (!db || !state || limit == 0) {
    return -1;
  }

  if (sqlite3_exec(db, "BEGIN IMMEDIATE TRANSACTION;", NULL, NULL, NULL) !=
      SQLITE_OK) {
    return -1;
  }

  /* 1. Statement for the control table */
  const char *sql_ctrl = "INSERT OR REPLACE INTO control (slot, epoch_hour, "
                         "day, hour, StorCtl_Mod, "
                         "OutWRte, InWRte, InOutWRte_RvrtTms, rate, saved) "
                         "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10);";

  sqlite3_stmt *stmt_ctrl = NULL;
  if (sqlite3_prepare_v2(db, sql_ctrl, -1, &stmt_ctrl, NULL) != SQLITE_OK) {
    (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }

  /* 2. Statement to update calculated metrics in the rate table */
  const char *sql_rate =
      "UPDATE rate SET consume = ?1, buy = ?2, sell = ?3, average = ?4 "
      "WHERE slot = ?5 AND epoch_hour = ?6;";

  sqlite3_stmt *stmt_rate = NULL;
  if (sqlite3_prepare_v2(db, sql_rate, -1, &stmt_rate, NULL) != SQLITE_OK) {
    sqlite3_finalize(stmt_ctrl);
    (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }

  for (size_t i = 0; i < limit; i++) {
    time_t target_epoch = base_epoch + ((time_t)i * 3600);
    size_t idx = hems_epoch_to_slot(target_epoch);

    const hems_slot_t *slot = &state->ring[idx];
    const hems_dispatch_t *disp = &state->schedule[idx];

    if (!slot->valid || slot->epoch_hour != target_epoch) {
      continue;
    }

    struct tm tm_val;
    localtime_r(&target_epoch, &tm_val);
    char day_buf[16];
    strftime(day_buf, sizeof(day_buf), "%Y-%m-%d", &tm_val);

    /* Bind and execute control table UPSERT */
    sqlite3_reset(stmt_ctrl);
    sqlite3_bind_int(stmt_ctrl, 1, (int)idx);
    sqlite3_bind_int64(stmt_ctrl, 2, (sqlite3_int64)target_epoch);
    sqlite3_bind_text(stmt_ctrl, 3, day_buf, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt_ctrl, 4, tm_val.tm_hour);
    sqlite3_bind_int(stmt_ctrl, 5, disp->stor_ctl_mod);
    sqlite3_bind_int(stmt_ctrl, 6, disp->out_w_rte);
    sqlite3_bind_int(stmt_ctrl, 7, disp->in_w_rte);
    sqlite3_bind_int(stmt_ctrl, 8, disp->rvrt_tms);
    sqlite3_bind_double(stmt_ctrl, 9, disp->rate);
    sqlite3_bind_double(stmt_ctrl, 10, disp->saved_wh);
    (void)sqlite3_step(stmt_ctrl);

    /* Bind and execute rate table UPDATE */
    sqlite3_reset(stmt_rate);
    sqlite3_bind_double(stmt_rate, 1, slot->consume);
    sqlite3_bind_double(stmt_rate, 2, slot->buy);
    sqlite3_bind_double(stmt_rate, 3, slot->sell);
    sqlite3_bind_double(stmt_rate, 4, slot->average);
    sqlite3_bind_int(stmt_rate, 5, (int)idx);
    sqlite3_bind_int64(stmt_rate, 6, (sqlite3_int64)target_epoch);
    (void)sqlite3_step(stmt_rate);
  }

  sqlite3_finalize(stmt_ctrl);
  sqlite3_finalize(stmt_rate);

  /* 3. Persist max-grid Hold-SoC oscillation guard state atomically */
  const char *sql_guard =
      "INSERT OR REPLACE INTO grid_guard (id, hold_active, hold_until_epoch) "
      "VALUES (1, ?1, ?2);";

  sqlite3_stmt *stmt_guard = NULL;
  if (sqlite3_prepare_v2(db, sql_guard, -1, &stmt_guard, NULL) != SQLITE_OK) {
    (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }
  sqlite3_bind_int(stmt_guard, 1, state->grid_hold_active ? 1 : 0);
  sqlite3_bind_int64(stmt_guard, 2,
                     (sqlite3_int64)state->grid_hold_until_epoch);
  if (sqlite3_step(stmt_guard) != SQLITE_DONE) {
    sqlite3_finalize(stmt_guard);
    (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }
  sqlite3_finalize(stmt_guard);

  /* 4. Persist 15-minute demand guard state atomically */
  const char *sql_dg =
      "INSERT OR REPLACE INTO demand_guard "
      "(id, bucket_start_epoch, last_sample_epoch, grid_import_ws, "
      "shave_active, demand_debt_wh) VALUES (1, ?1, ?2, ?3, ?4, ?5);";

  sqlite3_stmt *stmt_dg = NULL;
  if (sqlite3_prepare_v2(db, sql_dg, -1, &stmt_dg, NULL) != SQLITE_OK) {
    (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }
  sqlite3_bind_int64(stmt_dg, 1,
                     (sqlite3_int64)state->demand_guard.bucket_start_epoch);
  sqlite3_bind_int64(stmt_dg, 2,
                     (sqlite3_int64)state->demand_guard.last_sample_epoch);
  sqlite3_bind_double(stmt_dg, 3, state->demand_guard.grid_import_ws);
  sqlite3_bind_int(stmt_dg, 4, state->demand_guard.shave_active ? 1 : 0);
  sqlite3_bind_double(stmt_dg, 5, (double)state->demand_guard.demand_debt_wh);
  if (sqlite3_step(stmt_dg) != SQLITE_DONE) {
    sqlite3_finalize(stmt_dg);
    (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }
  sqlite3_finalize(stmt_dg);

  if (sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
    return -1;
  }

  (void)full_rebuild;
  return 0;
}

/**
 * @brief Checks if rate data covers at least `required_hours` ahead of
 * `base_epoch`.
 * @return true if coverage is sufficient, false if gaps or missing hours exist.
 */
bool hems_db_has_future_rates(sqlite3 *db, time_t base_epoch,
                              size_t required_hours) {
  if (!db || required_hours == 0)
    return false;

  /* Count distinct valid future hours present in rate table */
  const char *sql =
      "SELECT COUNT(*) FROM rate "
      "WHERE epoch_hour >= ?1 AND epoch_hour < ?2 AND rate IS NOT NULL;";

  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    return false;
  }

  time_t end_epoch = base_epoch + ((time_t)required_hours * 3600);
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)base_epoch);
  sqlite3_bind_int64(stmt, 2, (sqlite3_int64)end_epoch);

  int count = 0;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    count = sqlite3_column_int(stmt, 0);
  }
  sqlite3_finalize(stmt);

  return (count >= (int)required_hours);
}

/**
 * @brief Retrieves the spot rate of the current slot from the 48h `rate` ring
 * table, using the same slot-based lookup as `hems_db_persist_minute_telemetry`
 * so the value always matches the `power` table / web dashboard.
 */
int hems_db_get_current_rate(sqlite3 *db, time_t now_epoch, float *out_rate) {
  if (!db || !out_rate) {
    return -1;
  }

  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(db, "SELECT rate FROM rate WHERE slot = ?1;", -1,
                         &stmt, NULL) != SQLITE_OK) {
    return -1;
  }

  sqlite3_bind_int(stmt, 1, (int)hems_epoch_to_slot(now_epoch));
  int rc = -1;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    *out_rate = (float)sqlite3_column_double(stmt, 0);
    rc = 0;
  }
  sqlite3_finalize(stmt);
  return rc;
}

/**
 * @brief Reads persisted 15-minute demand guard state (for 1-minute triggers).
 */
int hems_db_get_demand_guard(sqlite3 *db, hems_demand_guard_t *out_dg) {
  if (!db || !out_dg) {
    return -1;
  }
  memset(out_dg, 0, sizeof(*out_dg));
  const char *sql =
      "SELECT bucket_start_epoch, last_sample_epoch, grid_import_ws, "
      "shave_active, demand_debt_wh FROM demand_guard WHERE id = 1;";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    return -1;
  }
  int rc = -1;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    out_dg->bucket_start_epoch = (time_t)sqlite3_column_int64(stmt, 0);
    out_dg->last_sample_epoch = (time_t)sqlite3_column_int64(stmt, 1);
    out_dg->grid_import_ws = sqlite3_column_double(stmt, 2);
    out_dg->shave_active = (sqlite3_column_int(stmt, 3) != 0);
    out_dg->demand_debt_wh = (float)sqlite3_column_double(stmt, 4);
    rc = 0;
  }
  sqlite3_finalize(stmt);
  return rc;
}

/**
 * @brief Appends one dispatch decision snapshot to `dispatch_log`.
 */
int hems_db_log_dispatch(sqlite3 *db, const hems_telemetry_t *tel,
                         const hems_dispatch_t *disp, int32_t slot) {
  if (!db || !tel || !disp) {
    return -1;
  }

  static const char *sql =
      "INSERT OR REPLACE INTO dispatch_log ("
      "epoch, date, slot, is_peak, mode_reason, stor_ctl_mod, out_w_rte,"
      "in_w_rte, rvrt_tms, rate, avg_peak_rate, max_profitable_rate,"
      "shifted_load_wh, cur_demand_wh, bat_soc_pct, bat_netto_wh, saved_wh,"
      "ac_grid_w, pv_w, pred_pv_w, pred_cons_w, avg15_grid_w, demand_debt_wh"
      ") VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?);";

  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
    return -1;
  }

  struct tm lt;
  localtime_r(&tel->now_epoch, &lt);
  char date_buf[20];
  strftime(date_buf, sizeof(date_buf), "%Y-%m-%d %H:%M:%S", &lt);

  sqlite3_bind_int64(st, 1, (sqlite3_int64)tel->now_epoch);
  sqlite3_bind_text(st, 2, date_buf, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 3, slot);
  sqlite3_bind_int(st, 4, disp->is_peak ? 1 : 0);
  sqlite3_bind_text(st, 5, disp->mode_reason[0] ? disp->mode_reason : "auto",
                    -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 6, (int)disp->stor_ctl_mod);
  sqlite3_bind_int(st, 7, disp->out_w_rte);
  sqlite3_bind_int(st, 8, disp->in_w_rte);
  sqlite3_bind_int(st, 9, disp->rvrt_tms);
  sqlite3_bind_double(st, 10, disp->rate);
  sqlite3_bind_double(st, 11, disp->avg_peak_rate);
  sqlite3_bind_double(st, 12, disp->max_profitable_rate);
  sqlite3_bind_double(st, 13, disp->shifted_load_wh);
  sqlite3_bind_double(st, 14, disp->cur_demand_wh);
  sqlite3_bind_double(st, 15, tel->bat_soc_pct);
  sqlite3_bind_double(st, 16, tel->bat_netto_wh);
  sqlite3_bind_double(st, 17, disp->saved_wh);
  sqlite3_bind_double(st, 18, tel->ac_grid_power_w);
  sqlite3_bind_double(st, 19, tel->pv_power_w);
  sqlite3_bind_double(st, 20, disp->pred_pv_w);
  sqlite3_bind_double(st, 21, disp->pred_cons_w);
  sqlite3_bind_double(st, 22, disp->avg15_grid_w);
  sqlite3_bind_double(st, 23, disp->demand_debt_wh);

  int rc = (sqlite3_step(st) == SQLITE_DONE) ? 0 : -1;
  sqlite3_finalize(st);
  return rc;
}

/**
 * @brief Exports the previous local day's `dispatch_log` rows as CSV into
 * `<db_dir>/dispatch_log_YYYY-MM-DD.txt` atomically, then prunes rows > 30d.
 */
int hems_db_export_dispatch_log_csv(sqlite3 *db, const char *db_path,
                                    time_t now_epoch) {
  if (!db || !db_path) {
    return -1;
  }

  /* Previous local calendar day (YYYY-MM-DD); -43200s is DST-safe at 00:00 */
  time_t prev_day = now_epoch - 43200;
  struct tm lt;
  localtime_r(&prev_day, &lt);
  char yday[16];
  strftime(yday, sizeof(yday), "%Y-%m-%d", &lt);

  /* Derive directory of db_path (same folder as solar.sqlite) */
  char dir_buf[256];
  const char *slash = strrchr(db_path, '/');
  if (slash) {
    size_t len = (size_t)(slash - db_path);
    if (len >= sizeof(dir_buf)) {
      len = sizeof(dir_buf) - 1;
    }
    memcpy(dir_buf, db_path, len);
    dir_buf[len] = '\0';
  } else {
    strcpy(dir_buf, ".");
  }

  char final_path[320];
  char tmp_path[336];
  snprintf(final_path, sizeof(final_path), "%s/dispatch_log_%s.txt", dir_buf,
           yday);
  snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);

  FILE *fp = fopen(tmp_path, "w");
  if (!fp) {
    return -1;
  }

  fprintf(fp,
          "epoch,date,slot,is_peak,mode_reason,stor_ctl_mod,out_w_rte,"
          "in_w_rte,rvrt_tms,rate,avg_peak_rate,max_profitable_rate,"
          "shifted_load_wh,cur_demand_wh,bat_soc_pct,bat_netto_wh,saved_wh,"
          "ac_grid_w,pv_w,pred_pv_w,pred_cons_w,avg15_grid_w,demand_debt_wh\n");

  static const char *sql =
      "SELECT epoch,date,slot,is_peak,mode_reason,stor_ctl_mod,out_w_rte,"
      "in_w_rte,rvrt_tms,rate,avg_peak_rate,max_profitable_rate,"
      "shifted_load_wh,cur_demand_wh,bat_soc_pct,bat_netto_wh,saved_wh,"
      "ac_grid_w,pv_w,pred_pv_w,pred_cons_w,avg15_grid_w,demand_debt_wh "
      "FROM dispatch_log WHERE date LIKE ? || '%' ORDER BY epoch ASC;";

  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
    fclose(fp);
    remove(tmp_path);
    return -1;
  }

  sqlite3_bind_text(st, 1, yday, -1, SQLITE_TRANSIENT);
  while (sqlite3_step(st) == SQLITE_ROW) {
    const char *d_txt = (const char *)sqlite3_column_text(st, 1);
    const char *r_txt = (const char *)sqlite3_column_text(st, 4);
    fprintf(fp,
            "%lld,%s,%d,%d,%s,%d,%d,%d,%d,%.2f,%.2f,%.2f,%.1f,%.1f,"
            "%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f\n",
            (long long)sqlite3_column_int64(st, 0), d_txt ? d_txt : "",
            sqlite3_column_int(st, 2), sqlite3_column_int(st, 3),
            r_txt ? r_txt : "auto", sqlite3_column_int(st, 5),
            sqlite3_column_int(st, 6), sqlite3_column_int(st, 7),
            sqlite3_column_int(st, 8), sqlite3_column_double(st, 9),
            sqlite3_column_double(st, 10), sqlite3_column_double(st, 11),
            sqlite3_column_double(st, 12), sqlite3_column_double(st, 13),
            sqlite3_column_double(st, 14), sqlite3_column_double(st, 15),
            sqlite3_column_double(st, 16), sqlite3_column_double(st, 17),
            sqlite3_column_double(st, 18), sqlite3_column_double(st, 19),
            sqlite3_column_double(st, 20), sqlite3_column_double(st, 21),
            sqlite3_column_double(st, 22));
  }
  sqlite3_finalize(st);
  fclose(fp);

  if (rename(tmp_path, final_path) != 0) {
    remove(tmp_path);
    return -1;
  }

  /* Prune dispatch_log entries older than 30 days */
  sqlite3_stmt *prune = NULL;
  if (sqlite3_prepare_v2(db, "DELETE FROM dispatch_log WHERE epoch < ?;", -1,
                         &prune, NULL) == SQLITE_OK) {
    sqlite3_bind_int64(prune, 1, (sqlite3_int64)(now_epoch - 30 * 86400));
    sqlite3_step(prune);
    sqlite3_finalize(prune);
  }
  return 0;
}
