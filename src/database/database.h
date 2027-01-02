/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file database.h
 * @brief SQLite3 persistence layer, bulk state loader, and telemetry rollup
 * interface.
 */

#ifndef HEMS_DATABASE_H
#define HEMS_DATABASE_H

#include <sqlite3.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "../model/hems_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Opens a SQLite database connection with WAL mode and a 5000ms busy
 * timeout.
 *
 * @param db_path File path to the SQLite database.
 * @param out_db  Output pointer to the opened `sqlite3` handle.
 * @return `SQLITE_OK` (0) on success, or an SQLite error code.
 */
int hems_db_open(const char *db_path, sqlite3 **out_db);

/**
 * @brief Initializes all required HEMS tables (`rate`, `control`, `grid_guard`,
 * etc.) and indices if they do not exist.
 *
 * @param db Open SQLite database handle.
 * @return `SQLITE_OK` (0) on success, or an SQLite error code.
 */
int hems_db_init_schema(sqlite3 *db);

/**
 * @brief Bulk-loads the 48-hour rate/forecast ring buffer, existing control
 * `saved` state, persisted max-grid guard latch, latest PV power, and
 * historical consumption buckets in a single pass.
 *
 * @param db         Open SQLite handle.
 * @param base_epoch Hour-aligned start epoch (`hems_align_hour(now)`).
 * @param cfg        System configuration.
 * @param state      Output in-memory HEMS state struct.
 * @param history    Optional output historical consumption table (may be NULL).
 * @param out_pv_w   Optional output latest PV DC power [W] (may be NULL).
 * @return `SQLITE_OK` (0) on success, or an SQLite error code.
 */
int hems_db_load_bulk(sqlite3 *db, time_t base_epoch, const hems_config_t *cfg,
                      hems_state_t *state, hems_load_history_t *history,
                      float *out_pv_w);

/**
 * @brief Atomically writes the computed dispatch schedule, rate metrics, and
 *        max-grid guard state to SQLite.
 *
 * Executes inside a `BEGIN IMMEDIATE TRANSACTION ... COMMIT` block.
 *
 * @param db          Open SQLite handle.
 * @param state       Computed HEMS state containing `schedule`, `ring`, and
 * guard latch.
 * @param base_epoch  Hour-aligned start epoch of the schedule.
 * @param horizon_len Number of hourly slots to persist.
 * @param replace_all If true, writes the full `horizon_len` window; if false,
 * updates only the active slot (`base_epoch`).
 * @return `SQLITE_OK` (0) on success, or -1 on failure.
 */
int hems_db_save_schedule_atomic(sqlite3 *db, const hems_state_t *state,
                                 time_t base_epoch, size_t horizon_len,
                                 bool replace_all);

/**
 * @brief Persists 1-minute power and flow samples and prunes rows older than
 * 48h.
 *
 * @param db       Open SQLite handle.
 * @param pwr_date Local timestamp `"YYYY-MM-DD HH:MM:SS"`.
 * @param pwr_day  Local date `"YYYY-MM-DD"`.
 * @param hour     Local hour (`0..23`).
 * @param now      Current UTC epoch.
 * @param bat_soc  Battery SoC [%].
 * @param pv       Array of 4 MPPT DC power values [W].
 * @param ac_pwr_w Grid meter AC power [W] (+import, -export).
 * @param flow_w   7-element array: `[akku_charge, akku_discharge, grid_to,
 * grid_from, load_consumer, load_generator, pv_production]` in Watts.
 * @return `SQLITE_OK` (0) on success, or an SQLite error code.
 */
int hems_db_persist_minute_telemetry(sqlite3 *db, const char *pwr_date,
                                     const char *pwr_day, int32_t hour,
                                     time_t now, float bat_soc,
                                     const float pv[4], float ac_pwr_w,
                                     const float flow_w[7]);

/**
 * @brief Aggregates the completed previous hour's `power`, `flow`, `forecast`,
 * and `radiation` records into the long-term `energy` history table.
 *
 * Replaces legacy `get_energy()`, `db_query_energy()`, `db_query_flow()`, and
 * `db_write_energy()` without wiping the `power` and `flow` tables at midnight.
 *
 * @param db               Open SQLite handle.
 * @param completed_epoch  Hour-aligned epoch of the hour that just finished
 * (`now - 3600`).
 * @param out_est_wh       Optional pointer to receive estimated solar Wh for
 * InfluxDB export.
 * @param out_flow_sums_wh Optional 7-element array to receive hourly flow Wh
 * sums for InfluxDB.
 * @return `SQLITE_OK` (0) on success, or an SQLite error code.
 */
int hems_db_rollup_hourly_energy(sqlite3 *db, time_t completed_epoch,
                                 float *out_est_wh, float out_flow_sums_wh[7]);

/**
 * @brief Checks if the active hour's slot in `control` is missing or has a
 * stale epoch.
 *
 * @param db        Open SQLite handle.
 * @param now_epoch Current UTC epoch.
 * @return `true` if schedule regeneration is required, `false` otherwise.
 */
bool hems_db_is_schedule_stale(sqlite3 *db, time_t now_epoch);

/**
 * @brief Retrieves the persisted `hems_dispatch_t` record for the current hour
 * slot.
 *
 * Used by `set_control`, the 1-minute max-grid guard, and the minute +2
 * verification check.
 *
 * @param db           Open SQLite handle.
 * @param now_epoch    Current UTC epoch.
 * @param out_dispatch Output dispatch struct.
 * @return 0 on success, -1 if no matching slot exists.
 */
int hems_db_get_active_dispatch(sqlite3 *db, time_t now_epoch,
                                hems_dispatch_t *out_dispatch);

/**
 * @brief Retrieves the persisted max-grid Hold-SoC oscillation guard latch
 * state.
 *
 * @param db              Open SQLite handle.
 * @param out_hold_active Output flag set to true if Hold-SoC latch is active.
 * @param out_hold_until  Output UTC epoch after which the latch may release.
 * @return 0 on success, -1 on SQLite error.
 */
int hems_db_get_grid_guard(sqlite3 *db, bool *out_hold_active,
                           time_t *out_hold_until);

bool hems_db_has_future_rates(sqlite3 *db, time_t base_epoch,
                              size_t required_hours);

/**
 * @brief Retrieves the spot rate of the current (hour-aligned) slot from the
 * 48h `rate` ring table.
 *
 * @param db        Open SQLite handle.
 * @param now_epoch Current UTC epoch; aligned to the top of the hour.
 * @param out_rate  Output rate in raw ring units (0.1 ct/kWh).
 * @return 0 on success, -1 if no rate exists for the current hour.
 */
int hems_db_get_current_rate(sqlite3 *db, time_t now_epoch, float *out_rate);

/**
 * @brief Retrieves the persisted 15-minute rolling-bucket demand guard state.
 *
 * @param db     Open SQLite handle.
 * @param out_dg Output demand guard struct.
 * @return 0 on success, -1 if no row exists or on SQLite error.
 */
int hems_db_get_demand_guard(sqlite3 *db, hems_demand_guard_t *out_dg);

/**
 * @brief Appends one dispatch decision snapshot to `dispatch_log`.
 *
 * @param db   Open SQLite handle.
 * @param tel  Live plant telemetry snapshot.
 * @param disp Active dispatch command and optimizer diagnostics.
 * @param slot Current 48h ring buffer slot index (`0..47`).
 * @return 0 on success, -1 on SQLite error.
 */
int hems_db_log_dispatch(sqlite3 *db, const hems_telemetry_t *tel,
                         const hems_dispatch_t *disp, int32_t slot);

/**
 * @brief Exports the previous local day's `dispatch_log` rows as CSV into
 * `<db_dir>/dispatch_log_YYYY-MM-DD.txt` atomically, then prunes rows > 30d.
 *
 * @param db        Open SQLite handle.
 * @param db_path   File path of the SQLite database (used to derive output
 * dir).
 * @param now_epoch Current UTC epoch (typically invoked at local 00:00).
 * @return 0 on success, -1 on file or SQLite error.
 */
int hems_db_export_dispatch_log_csv(sqlite3 *db, const char *db_path,
                                    time_t now_epoch);

#ifdef __cplusplus
}
#endif

#endif /* HEMS_DATABASE_H */