/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file main.c
 * @brief Main entry point and 1-minute cron orchestrator for Sunny HEMS.
 */

#define _POSIX_C_SOURCE 200809L

#include <math.h>
#include <sqlite3.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "config/conf.h"
#include "core/optimizer.h"
#include "database/database.h"
#include "drivers/sunspec_modbus.h"
#include "export/dashboard.h"
#include "services/services.h"
#include "utils/datetime.h"
#include "utils/log.h"

/* -- Global variables -- */
int log_setdebug = 0;
int log_settime = 0;
int log_mbus = 0;
const char *SQLITE_DB = NULL;
const char *EXPORT_PATH = NULL;

int main(int argc, char *argv[]) {
  setvbuf(stdout, NULL, _IONBF, 0);

  int opt = 0;
  char *str_cfg_file = NULL;

  const char *s_log_debug = getenv("LOGDEBUG");
  const char *s_log_time = getenv("LOGTIME");

  if (s_log_debug && s_log_debug[0] == '1') {
    log_setdebug = 1;
  }
  if (s_log_time && s_log_time[0] == '1') {
    log_settime = 1;
  }

  /* Parse command-line arguments */
  while ((opt = getopt(argc, argv, "d:o:c:m")) != -1) {
    switch (opt) {
    case 'd':
      SQLITE_DB = optarg;
      break;
    case 'o':
      EXPORT_PATH = optarg;
      break;
    case 'c':
      str_cfg_file = optarg;
      break;
    case 'm':
      log_mbus = 1;
      break;
    default:
      LOGERR("%s",
             "Usage: sunny -c <cfg file> -d <db path> [-o <export path>] [-m]");
      exit(EXIT_FAILURE);
    }
  }

  if (!str_cfg_file || !SQLITE_DB) {
    LOGERR("%s",
           "Usage: sunny -c <cfg file> -d <db path> [-o <export path>] [-m]");
    exit(EXIT_FAILURE);
  }

  /* Initialize and load configuration */
  hems_config_t cfg;
  hems_endpoints_t ep;
  hems_config_init_defaults(&cfg, &ep);

  if (hems_config_load_yaml(str_cfg_file, &cfg, &ep) != 0) {
    LOGWRN("Could not read configuration file '%s' ... using defaults",
           str_cfg_file);
  }

  time_t now = time(NULL);
  struct tm local_tm;
  localtime_r(&now, &local_tm);
  char time_buf[HEMS_DATE_STR_LEN];
  hems_format_datetime(time_buf, sizeof(time_buf), &local_tm);
  LOGINF("sunny started: %s", time_buf);

  sqlite3 *db = NULL;
  if (hems_db_open(SQLITE_DB, &db) != SQLITE_OK) {
    LOGERR("Failed to open SQLite database: %s", SQLITE_DB);
    hems_config_free(&ep);
    exit(EXIT_FAILURE);
  }
  if (hems_db_init_schema(db) != SQLITE_OK) {
    LOGERR("Failed to initialize SQLite schema: %s", sqlite3_errmsg(db));
  }

  int32_t hour = local_tm.tm_hour;
  int32_t minute = local_tm.tm_min;

  /* ------------------------------------------------------------------ *
   * 1. EVERY MINUTE: Sample telemetry via Modbus/HTTP & persist        *
   * ------------------------------------------------------------------ */
  hems_modbus_telemetry_t mb_tel = {0};
  float ac_pwr_w = 0.0f;
  float flow_w[7] = {0};
  bool telemetry_ok = false;

  if (hems_modbus_read_telemetry(ep.modbus_ip, ep.modbus_port, &cfg, &mb_tel) ==
      0) {
    telemetry_ok =
        (hems_service_read_inverter_http(&ep, &ac_pwr_w, flow_w) == 0);
    if (telemetry_ok) {
      char day_buf[HEMS_DAY_STR_LEN];
      hems_format_day(day_buf, sizeof(day_buf), &local_tm);
      (void)hems_db_persist_minute_telemetry(db, time_buf, day_buf, hour, now,
                                             mb_tel.bat_soc_pct, mb_tel.pv_dc_w,
                                             ac_pwr_w, flow_w);
      /* Current hour's spot rate from the 48h ring (raw units, as legacy
       * influx.c pushed it; the web dashboard divides by 10 for ct). */
      float cur_rate = 0.0f;
      (void)hems_db_get_current_rate(db, now, &cur_rate);
      hems_service_push_influx_power(
          &ep, mb_tel.bat_soc_pct, mb_tel.pv_dc_w,
          (ac_pwr_w > 0 ? ac_pwr_w : 0.0f), (ac_pwr_w < 0 ? -ac_pwr_w : 0.0f),
          flow_w[6] / 60.0f, flow_w[3], flow_w[2], cur_rate);
      hems_service_push_influx_flow(&ep, flow_w);
    }
  }

  /* ------------------------------------------------------------------ *
   * 2. EVERY HOUR (minute == 0): Roll up previous hour into `energy`   *
   * ------------------------------------------------------------------ */
  if (minute == 0) {
    time_t completed_epoch = now - 3600;
    float est_wh = 0.0f;
    float flow_sums_wh[7] = {0.0f};
    if (hems_db_rollup_hourly_energy(db, completed_epoch, &est_wh,
                                     flow_sums_wh) == SQLITE_OK) {
      hems_service_push_influx_energy(&ep, est_wh, flow_sums_wh);
    }
    if (hour == 0) {
      if (hems_db_export_dispatch_log_csv(db, SQLITE_DB, now) == 0) {
        LOGINF("%s", "Exported previous day dispatch_log CSV.");
      }
    }
  }

  /* ------------------------------------------------------------------ *
   * 3. TIME-GATED CLOUD APIS: Solcast forecasts & Day-ahead prices     *
   * ------------------------------------------------------------------ */
  if ((hour == 1) && minute == 12) {
    (void)hems_service_fetch_solcast(db, &ep, &cfg);
  }

  /* Fetch GeoSphere radiation/temperature forecast one minute after Solcast */
  if ((hour == 1 || hour == 7 || hour == 10 || hour == 12 || hour == 14 ||
       hour == 17 || hour == 22) &&
      minute == 12) {
    (void)hems_service_fetch_geosphere(db, now, &ep);
  }

  /*
   * Day-ahead rates publish around 13:00-14:00 CET.
   * 1) Standard schedule: hour == 14 && minute == 12 (or top of midnight)
   * 2) Missing future: API was delayed, retry every 15 minutes.
   * 3) Critical missing: Current hour is missing (startup/migration), fetch
   * immediately.
   */
  bool rates_updated = false;
  time_t base_epoch = hems_align_hour(now);
  bool scheduled_fetch =
      (hour == 14 && minute == 12) || (hour == 0 && minute == 0);

  size_t needed_ahead = (size_t)((24 - hour) + 24);
  if (needed_ahead > (size_t)cfg.lookahead_hours && cfg.lookahead_hours > 0) {
    needed_ahead = (size_t)cfg.lookahead_hours;
  }

  bool missing_future_rates =
      (hour >= 14) && !hems_db_has_future_rates(db, base_epoch, needed_ahead);
  bool critical_missing = !hems_db_has_future_rates(db, base_epoch, 1);

  if (scheduled_fetch || critical_missing ||
      (missing_future_rates && (minute % 15 == 0))) {
    LOGINF("Fetching day-ahead rates (scheduled=%d, missing_future=%d, "
           "critical=%d)",
           scheduled_fetch, missing_future_rates, critical_missing);

    if (hems_service_fetch_dayahead_rates(db, now, &ep, &cfg) == 0) {
      rates_updated = true;
    }
  }

  /* Check once whether a manual dashboard override is active, pending, or
   * just expired (active manual overrides always bypass maxGrid guard) */
  bool has_manual_override = false;
  bool override_pending = false;
  bool override_expired = false;
  char ovr_mode[32] = "auto";
  int ovr_power = 0;
  time_t ovr_expires = 0;
  {
    sqlite3_stmt *stmt = NULL;
    const char *sql_ovr = "SELECT mode, power_w, expires_epoch, pending "
                          "FROM override WHERE id = 1;";
    if (sqlite3_prepare_v2(db, sql_ovr, -1, &stmt, NULL) == SQLITE_OK) {
      if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *mode_txt = (const char *)sqlite3_column_text(stmt, 0);
        if (mode_txt) {
          snprintf(ovr_mode, sizeof(ovr_mode), "%s", mode_txt);
        }
        ovr_power = sqlite3_column_int(stmt, 1);
        ovr_expires = (time_t)sqlite3_column_int64(stmt, 2);
        override_pending = (sqlite3_column_int(stmt, 3) != 0);

        if (strcmp(ovr_mode, "auto") != 0) {
          if (ovr_expires > now) {
            has_manual_override = true;
          } else if (ovr_expires > 0) {
            override_expired = true;
          }
        }
      }
      sqlite3_finalize(stmt);
    }
  }

  /* ------------------------------------------------------------------ *
   * 4. CONTROL & OPTIMIZATION (Every interval, top of hour, or guard)  *
   * ------------------------------------------------------------------ */
  bool is_interval = (minute == 0) ||
                     (cfg.interval_min > 0 && (minute % cfg.interval_min) == 0);
  bool is_stale = hems_db_is_schedule_stale(db, now);
  bool grid_guard_event = false;

  /* Keep active overrides refreshed on Modbus before 900s rvrt_tms expires */
  bool override_keepalive = has_manual_override && ((minute % 10) == 0);
  bool override_event =
      override_pending || override_expired || override_keepalive;

  if (!has_manual_override && !override_event && !is_interval && !is_stale &&
      !rates_updated && telemetry_ok &&
      (cfg.max_grid > 0 || cfg.max_demand_15m_w > 0)) {
    bool hold_active = false;
    time_t hold_until = 0;
    (void)hems_db_get_grid_guard(db, &hold_active, &hold_until);

    hems_dispatch_t cur_disp = {0};
    bool has_disp = (hems_db_get_active_dispatch(db, now, &cur_disp) == 0 &&
                     cur_disp.epoch_hour == base_epoch);

    float max_grid_w = (float)cfg.max_grid;
    float hyst_w = fminf(HEMS_GRID_HYST_W, max_grid_w * 0.25f);
    float base_grid_w = ac_pwr_w - flow_w[0];

    if (cfg.max_grid > 0) {
      if (ac_pwr_w > max_grid_w && has_disp && cur_disp.out_w_rte < 0) {
        LOGWRN("Grid import %.0f W > maxGrid %d W: triggering Hold-SoC",
               ac_pwr_w, cfg.max_grid);
        grid_guard_event = true;
      } else if (hold_active && now >= hold_until &&
                 base_grid_w <= (max_grid_w - hyst_w)) {
        LOGINF("Grid guard cooldown complete (base %.0f W <= %.0f W): "
               "re-evaluating",
               base_grid_w, max_grid_w - hyst_w);
        grid_guard_event = true;
      }
    }

    if (!grid_guard_event && cfg.max_demand_15m_w > 0) {
      hems_demand_guard_t dg = {0};
      (void)hems_db_get_demand_guard(db, &dg);
      if (ac_pwr_w > (float)(cfg.max_demand_15m_w - 400) || dg.shave_active ||
          dg.demand_debt_wh > 10.0f) {
        grid_guard_event = true;
      }
    }
  }

  if (is_interval || is_stale || rates_updated || grid_guard_event ||
      override_event) {
    hems_state_t state = {0};
    hems_telemetry_t tel = {.now_epoch = now,
                            .local_hour = hour,
                            .local_minute = minute,
                            .bat_soc_pct = mb_tel.bat_soc_pct,
                            .bat_brutto_wh = mb_tel.bat_brutto_wh,
                            .bat_netto_wh = mb_tel.bat_netto_wh,
                            .pv_power_w = mb_tel.pv_sum_w,
                            .ac_grid_power_w = ac_pwr_w,
                            .bat_charge_w = flow_w[0],
                            .bat_discharge_w = flow_w[1],
                            .dhw_actual_temp_c = -999.0f,
                            .dhw_setpoint_temp_c = -999.0f};

    if (cfg.enable_heatpump) {
      (void)hems_service_read_dhw_temps(&ep, &tel.dhw_actual_temp_c,
                                        &tel.dhw_setpoint_temp_c);
    }

    hems_load_history_t history = {0};
    if (hems_db_load_bulk(db, base_epoch, &cfg, &state, &history, NULL) != 0) {
      LOGERR("Failed to bulk-load state from SQLite (base_epoch=%ld)",
             (long)base_epoch);
    }

    /* Safe fallback if cfg.lookahead_hours is 0 or > HEMS_BUFFER_SIZE (48) */
    size_t horizon =
        (cfg.lookahead_hours > 0 && cfg.lookahead_hours <= HEMS_BUFFER_SIZE)
            ? (size_t)cfg.lookahead_hours
            : (size_t)HEMS_LOOKAHEAD_HOURS;

    /* Ensure every valid slot in the horizon has a predicted consumption value
     */
    for (size_t h = 0; h < horizon; h++) {
      time_t slot_epoch = base_epoch + ((time_t)h * 3600);
      size_t idx = hems_epoch_to_slot(slot_epoch);
      hems_slot_t *slot = &state.ring[idx];
      if (slot->valid && slot->epoch_hour == slot_epoch &&
          slot->consume == 0.0f) {
        struct tm slot_tm;
        localtime_r(&slot_epoch, &slot_tm);
        float pred_cons = 0.0f;
        if (optimizer_predict_consumption(&history, slot_tm.tm_wday,
                                          slot_tm.tm_hour, &cfg, false,
                                          &pred_cons) == 0) {
          slot->consume = pred_cons;
        }
      }
    }

    if (optimizer_compute_rate_stats(&state, base_epoch, horizon, &cfg) == 0) {
      size_t peaks = optimizer_detect_peaks(&state, base_epoch, horizon, &cfg);
      LOGDBG("Detected %zu peak entries across %zu-hour horizon (median=%.2f)",
             peaks, horizon, state.window_median_rate);

      bool full_rebuild =
          (hour == 0 && minute == 0) || is_stale || rates_updated;
      optimizer_compute_schedule(&state, &tel, &cfg, full_rebuild,
                                 hems_service_community_cb, (void *)&ep);

      if (hems_db_save_schedule_atomic(db, &state, base_epoch,
                                       full_rebuild ? horizon : 1,
                                       full_rebuild) != 0) {
        LOGERR(
            "%s",
            "hems_db_save_schedule_atomic failed to persist control schedule!");
      }
    } else {
      LOGWRN("optimizer_compute_rate_stats found no valid rate slots starting "
             "at epoch=%ld",
             (long)base_epoch);
    }

    /* Dispatch active command (with optional manual override) to inverter via
     * Modbus */
    hems_dispatch_t active = state.schedule[hems_epoch_to_slot(base_epoch)];
    if (active.epoch_hour == 0) {
      /* Fallback if schedule wasn't populated in RAM */
      active.epoch_hour = base_epoch;
      active.local_hour = hour;
      active.rate = state.ring[hems_epoch_to_slot(base_epoch)].rate;
      active.rvrt_tms = (uint16_t)(3600 - (now % 3600));
    }

    if (has_manual_override) {
      int32_t clamped_pow = (ovr_power < 0) ? 0 : ovr_power;
      if (strcmp(ovr_mode, "hold_soc") == 0) {
        active.stor_ctl_mod = HEMS_CTL_MODE_OUT;
        active.out_w_rte = 0;
        active.in_w_rte = 0;
      } else if (strcmp(ovr_mode, "force_charge") == 0) {
        int32_t max_lim =
            (cfg.m_charge_rate_w > 0 && cfg.m_charge_rate_w <= INT16_MAX)
                ? cfg.m_charge_rate_w
                : INT16_MAX;
        if (clamped_pow > max_lim) {
          clamped_pow = max_lim;
        }
        active.stor_ctl_mod = HEMS_CTL_MODE_OUT;
        active.out_w_rte = (int16_t)(-clamped_pow);
        active.in_w_rte = 0;
      } else if (strcmp(ovr_mode, "force_discharge") == 0) {
        int32_t max_lim =
            (cfg.m_dcharge_rate_w > 0 && cfg.m_dcharge_rate_w <= INT16_MAX)
                ? cfg.m_dcharge_rate_w
                : INT16_MAX;
        if (clamped_pow > max_lim) {
          clamped_pow = max_lim;
        }
        active.stor_ctl_mod = HEMS_CTL_MODE_OUT;
        active.out_w_rte = (int16_t)clamped_pow;
        active.in_w_rte = 0;
      }
      time_t rem_sec = ovr_expires - now;
      if (rem_sec > 900) {
        active.rvrt_tms = 900;
      } else if (rem_sec > 60) {
        active.rvrt_tms = (uint16_t)rem_sec;
      } else {
        active.rvrt_tms = 60;
      }
      strncpy(active.mode_reason, "override", sizeof(active.mode_reason) - 1);
      active.mode_reason[sizeof(active.mode_reason) - 1] = '\0';
      LOGINF("Active override mode='%s' requested=%d W rvrt=%u s", ovr_mode,
             active.out_w_rte, (unsigned)active.rvrt_tms);
    }

    (void)hems_db_log_dispatch(db, &tel, &active,
                               (int32_t)hems_epoch_to_slot(base_epoch));

    int mb_rc = hems_modbus_write_dispatch(ep.modbus_ip, ep.modbus_port,
                                           &active, cfg.enable_control);

    /* Acknowledge pending override (or clear expired override) once applied */
    if ((override_pending || override_expired) &&
        (!cfg.enable_control || mb_rc == 0)) {
      if (override_expired) {
        (void)sqlite3_exec(db,
                           "UPDATE override SET mode = 'auto', power_w = 0, "
                           "expires_epoch = 0, pending = 0 WHERE id = 1;",
                           NULL, NULL, NULL);
        LOGINF("%s", "Manual override expired; returned control to MPC.");
      } else {
        (void)sqlite3_exec(db, "UPDATE override SET pending = 0 WHERE id = 1;",
                           NULL, NULL, NULL);
        LOGINF("Manual override '%s' applied to inverter.", ovr_mode);
      }
    }

    if (active.dhw_update_req) {
      (void)hems_service_write_dhw_setpoint(&ep, active.dhw_new_setpoint_c);
    }
  }

  /* ------------------------------------------------------------------ *
   * 5. MINUTE +2 VERIFICATION: Confirm inverter accepted OutWRte       *
   * ------------------------------------------------------------------ */
  if (minute == 2 && cfg.enable_control && !has_manual_override) {
    hems_dispatch_t active_disp = {0};
    if (hems_db_get_active_dispatch(db, now, &active_disp) == 0) {
      bool matches = false;
      if (hems_modbus_verify_dispatch(ep.modbus_ip, ep.modbus_port,
                                      active_disp.out_w_rte, &matches) == 0 &&
          !matches) {
        (void)hems_modbus_write_dispatch(ep.modbus_ip, ep.modbus_port,
                                         &active_disp, true);
      }
    }
  }

  /* ------------------------------------------------------------------ *
   * 6. EVERY MINUTE: Atomic export of `energy_data.js`                 *
   * ------------------------------------------------------------------ */
  if (ep.dashboard_enabled && EXPORT_PATH) {
    (void)hems_export_dashboard_js(db, EXPORT_PATH, cfg.t_wh_bat, cfg.min_soc);
  }

  /* Clean up */
  sqlite3_close(db);
  hems_config_free(&ep);

  LOGINF("%s", "stopped.");
  return EXIT_SUCCESS;
}