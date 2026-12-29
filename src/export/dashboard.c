/**
 * @file dashboard.c
 * @brief Atomic JavaScript dashboard telemetry exporter (`energy_data.js`).
 *
 * This module exports the internal SQLite database state to a JavaScript file
 * used by the frontend. It seamlessly merges historical actuals with future
 * solar predictions and handles real-time manual override injection.
 *
 * @copyright MIT License
 */

#define _POSIX_C_SOURCE 200809L

#include "dashboard.h"

#include <locale.h>
#include <math.h>
#include <sqlite3.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../core/optimizer.h"
#include "../utils/log.h"

#define DASH_HISTORY_LEN 60

/**
 * @brief Writes a C double array as a formatted JavaScript array.
 *
 * @param f File pointer to the open temporary JS file.
 * @param name The name of the JavaScript variable (appended to `window.`).
 * @param arr Pointer to the array of doubles.
 * @param count The number of elements to write.
 */
static void write_js_double_array(FILE *f, const char *name, const double *arr,
                                  int count) {
  fprintf(f, "window.%s = [", name);
  for (int i = 0; i < count; i++) {
    fprintf(f, "%.2f%s", arr[i], (i < count - 1) ? ", " : "");
  }
  fprintf(f, "];\n");
}

/**
 * @brief Writes a JS string literal while escaping single quotes and
 * backslashes.
 *
 * @param f File pointer to the open temporary JS file.
 * @param s The null-terminated C string to escape.
 */
static void write_js_escaped_str(FILE *f, const char *s) {
  fputc('\'', f);
  if (s) {
    for (; *s != '\0'; s++) {
      if (*s == '\'' || *s == '\\') {
        fputc('\\', f);
      }
      if ((unsigned char)*s >= 0x20) {
        fputc(*s, f);
      }
    }
  }
  fputc('\'', f);
}

/**
 * @brief Exports HEMS telemetry data to an atomic JS file for web consumption.
 *
 * Gathers power history, energy totals, spot prices, solar forecast data, and
 * active command states. Uses a temporary file (`.tmp`) and renames it upon
 * completion to prevent the webserver from serving partial files.
 *
 * @param db Pointer to the active SQLite database connection.
 * @param export_path The destination filepath (e.g.,
 * "/path/to/energy_data.js").
 * @param t_wh_bat Total nominal battery capacity [Wh] from config.
 * @param min_soc Minimum reserve SoC [%] from inverter/config.
 * @return int 0 on success, -1 on failure.
 */
int hems_export_dashboard_js(sqlite3 *db, const char *export_path,
                             int32_t t_wh_bat, int32_t min_soc) {
  if (!db || !export_path) {
    return -1;
  }

  char tmp_path[512];
  int path_len = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", export_path);
  if (path_len < 0 || (size_t)path_len >= sizeof(tmp_path)) {
    LOGERR("Export path too long: %s", export_path);
    return -1;
  }

  const char *sql_power = "SELECT epoch, bat, pvsum, pwin, pwout, fromgrid, "
                          "togrid, rate "
                          "FROM (SELECT * FROM power ORDER BY epoch DESC LIMIT "
                          "60) ORDER BY epoch ASC;";

  const char *sql_energy =
      "SELECT date, rate, estimated, produced, grad, grid_to, grid_from, "
      "akku_charge, akku_discharge "
      "FROM (SELECT * FROM energy ORDER BY date DESC LIMIT 24) ORDER BY date "
      "ASC;";

  long timestamps[DASH_HISTORY_LEN];
  double batterySoC[DASH_HISTORY_LEN], pvPower[DASH_HISTORY_LEN];
  double gridRate[DASH_HISTORY_LEN], gridPower[DASH_HISTORY_LEN];
  double last_pwin_w = 0.0, last_pwout_w = 0.0;

  double energyRate[24], pvEstimated[24], pvProduced[24], sunGrad[24];
  double gridTo[24], gridFrom[24], akkuCharge[24], akkuDischarge[24];

  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(db, sql_power, -1, &stmt, NULL) != SQLITE_OK) {
    return -1;
  }

  int count_power = 0;
  while (sqlite3_step(stmt) == SQLITE_ROW && count_power < DASH_HISTORY_LEN) {
    timestamps[count_power] = (long)sqlite3_column_int64(stmt, 0);
    batterySoC[count_power] = sqlite3_column_double(stmt, 1);
    pvPower[count_power] = sqlite3_column_double(stmt, 2);
    last_pwin_w = sqlite3_column_double(stmt, 3);
    last_pwout_w = sqlite3_column_double(stmt, 4);
    double fromGrid = sqlite3_column_double(stmt, 5);
    double toGrid = sqlite3_column_double(stmt, 6);
    double rate = sqlite3_column_double(stmt, 7);

    gridPower[count_power] = toGrid - fromGrid; /* export > 0, import < 0 */
    gridRate[count_power] = rate / 10.0;
    count_power++;
  }
  sqlite3_finalize(stmt);

  if (count_power == 0) {
    return -1;
  }

  if (sqlite3_prepare_v2(db, sql_energy, -1, &stmt, NULL) != SQLITE_OK) {
    return -1;
  }

  int count_energy = 0;
  while (sqlite3_step(stmt) == SQLITE_ROW && count_energy < 24) {
    energyRate[count_energy] = sqlite3_column_double(stmt, 1) / 10.0;
    pvEstimated[count_energy] = sqlite3_column_double(stmt, 2);
    pvProduced[count_energy] = sqlite3_column_double(stmt, 3);
    sunGrad[count_energy] = sqlite3_column_double(stmt, 4);
    gridTo[count_energy] = fabs(sqlite3_column_double(stmt, 5)); /* export: + */
    gridFrom[count_energy] =
        -fabs(sqlite3_column_double(stmt, 6)); /* import: - */
    akkuCharge[count_energy] =
        -fabs(sqlite3_column_double(stmt, 7)); /* charge: - */
    akkuDischarge[count_energy] =
        fabs(sqlite3_column_double(stmt, 8)); /* discharge: + */
    count_energy++;
  }
  sqlite3_finalize(stmt);

  time_t now = time(NULL);
  time_t cur_epoch_hour = hems_align_hour(now);
  size_t cur_slot = hems_epoch_to_slot(cur_epoch_hour);

  double medianRate = 0.0;
  int active_mod = 0, active_out_w = 0, active_rvrt = 0;
  double saved_wh = 0.0;

  /* Fetch active control parameters and window median spot price (`average`) in
   * one query. */
  const char *sql_ctrl =
      "SELECT c.StorCtl_Mod, c.OutWRte, c.InOutWRte_RvrtTms, "
      "COALESCE(r.average, c.rate, "
      "  (SELECT rate FROM rate WHERE epoch_hour >= ?2 ORDER BY rate ASC "
      "LIMIT 1 OFFSET (SELECT COUNT(*)/2 FROM rate WHERE epoch_hour >= ?2))"
      ") "
      "FROM control c "
      "LEFT JOIN rate r ON c.slot = r.slot AND c.epoch_hour = r.epoch_hour "
      "WHERE c.slot = ?1 AND c.epoch_hour = ?2;";

  if (sqlite3_prepare_v2(db, sql_ctrl, -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_int(stmt, 1, (int)cur_slot);
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)cur_epoch_hour);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      active_mod = sqlite3_column_int(stmt, 0);
      active_out_w = sqlite3_column_int(stmt, 1);
      active_rvrt = sqlite3_column_int(stmt, 2);
      medianRate = sqlite3_column_double(stmt, 3);
    }
    sqlite3_finalize(stmt);
  }

  /* Fallback safety net if control table has no entry for this slot yet */
  if (medianRate <= 0.0) {
    sqlite3_stmt *fallback_stmt = NULL;
    if (sqlite3_prepare_v2(
            db, "SELECT average FROM rate WHERE epoch_hour = ?1 LIMIT 1;", -1,
            &fallback_stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_int64(fallback_stmt, 1, (sqlite3_int64)cur_epoch_hour);
      if (sqlite3_step(fallback_stmt) == SQLITE_ROW) {
        medianRate = sqlite3_column_double(fallback_stmt, 0);
      }
      sqlite3_finalize(fallback_stmt);
    }
  }

  char mode_str[32] = "automatic";
  bool ovr_pending = false;
  char ovr_pending_mode[32] = "";
  time_t ovr_expires_epoch = 0;

  /* Pull manual override state (applied vs pending) */
  if (sqlite3_prepare_v2(db,
                         "SELECT mode, power_w, expires_epoch, pending FROM "
                         "override WHERE id = 1;",
                         -1, &stmt, NULL) == SQLITE_OK) {
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      const char *m = (const char *)sqlite3_column_text(stmt, 0);
      int ovr_power = sqlite3_column_int(stmt, 1);
      time_t exp_ep = (time_t)sqlite3_column_int64(stmt, 2);
      int pend = sqlite3_column_int(stmt, 3);

      if (ovr_power < 0)
        ovr_power = 0;
      if (ovr_power > 30000)
        ovr_power = 30000;

      if (pend != 0) {
        ovr_pending = true;
        if (m) {
          snprintf(ovr_pending_mode, sizeof(ovr_pending_mode), "%s", m);
        }
      } else if (m && strcmp(m, "auto") != 0 && exp_ep > now) {
        ovr_expires_epoch = exp_ep;
        snprintf(mode_str, sizeof(mode_str), "%s", m);
        if (strcmp(m, "hold_soc") == 0) {
          active_mod = 2; /* HEMS_CTL_MODE_OUT */
          active_out_w = 0;
        } else if (strcmp(m, "force_charge") == 0) {
          active_mod = 2;
          active_out_w = -ovr_power;
        } else if (strcmp(m, "force_discharge") == 0) {
          active_mod = 2;
          active_out_w = ovr_power;
        }
        time_t rem_s = exp_ep - now;
        active_rvrt = (rem_s > 900) ? 900 : (int)((rem_s > 60) ? rem_s : 60);
      }
    }
    sqlite3_finalize(stmt);
  }

  char ring_labels[48][24];
  double ring_rates[48] = {0};
  double ring_pv[48] = {0};
  double ring_dispatch[48] = {0};
  int ring_count = 0;
  time_t ring_start_epoch = 0;
  time_t ring_end_epoch = 0;

  /*
   * 48-HOUR LOOK-AHEAD:
   * 1. Matches `r.hour = c.hour` so stale entries from 48h ago are ignored.
   * 2. For historical hours, prioritizes logged `r.produce` actuals.
   * 3. For future hours, merges 30-min forecast chunks into 1-hour sums
   * (`fs_exact`).
   * 4. If tomorrow's forecast isn't fetched yet, falls back to latest solar
   * curve by hour of day
   * (`fs_hour`).
   */
  const char *sql_ring =
      "SELECT r.epoch_hour, r.hour, r.rate, "
      "  CASE WHEN r.epoch_hour < ?2 AND r.produce > 0.0 "
      "    THEN r.produce "
      "    ELSE COALESCE(fs_exact.hourly_sun, fs_hour.hourly_sun, r.produce, "
      "0.0) "
      "  END, "
      "  COALESCE(c.OutWRte, 0) "
      "FROM rate r "
      "LEFT JOIN control c ON r.slot = c.slot AND r.hour = c.hour "
      "LEFT JOIN ("
      "  SELECT (epoch / 3600) * 3600 AS top_of_hour, SUM(sun) AS hourly_sun "
      "  FROM forecast GROUP BY top_of_hour"
      ") fs_exact ON r.epoch_hour = fs_exact.top_of_hour "
      "LEFT JOIN ("
      "  SELECT hour, SUM(sun) AS hourly_sun "
      "  FROM forecast "
      "  WHERE day = (SELECT MAX(day) FROM forecast WHERE hour = 12) "
      "  GROUP BY hour"
      ") fs_hour ON r.hour = fs_hour.hour "
      "WHERE r.epoch_hour >= ?1 ORDER BY r.epoch_hour ASC LIMIT 48;";

  if (sqlite3_prepare_v2(db, sql_ring, -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)(cur_epoch_hour - 6 * 3600));
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)cur_epoch_hour);

    while (sqlite3_step(stmt) == SQLITE_ROW && ring_count < 48) {
      time_t ep = (time_t)sqlite3_column_int64(stmt, 0);
      if (ring_count == 0)
        ring_start_epoch = ep;
      ring_end_epoch = ep;

      int h = sqlite3_column_int(stmt, 1);

      struct tm tm_ep;
      localtime_r(&ep, &tm_ep);
      char day_abbr[16];
      strftime(day_abbr, sizeof(day_abbr), "%a", &tm_ep);
      snprintf(ring_labels[ring_count], sizeof(ring_labels[0]), "%s %02d:00",
               day_abbr, h);

      ring_rates[ring_count] = sqlite3_column_double(stmt, 2) / 10.0;
      ring_pv[ring_count] = sqlite3_column_double(stmt, 3);

      /* Inject override into current hour chart visually */
      if (ep == cur_epoch_hour && strcmp(mode_str, "automatic") != 0) {
        ring_dispatch[ring_count] = active_out_w;
      } else {
        ring_dispatch[ring_count] = sqlite3_column_double(stmt, 4);
      }
      ring_count++;
    }
    sqlite3_finalize(stmt);
  }

  FILE *f = fopen(tmp_path, "w");
  if (!f) {
    LOGERR("Failed to open temporary export file: %s", tmp_path);
    return -1;
  }

  /* Ensure '.' decimal separator for valid JS numbers regardless of process
   * locale */
  locale_t c_loc = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
  locale_t old_loc = (c_loc != (locale_t)0) ? uselocale(c_loc) : (locale_t)0;

  struct tm local_tm;
  localtime_r(&now, &local_tm);
  char time_str[32];
  strftime(time_str, sizeof(time_str), "%H:%M:%S", &local_tm);

  int last = count_power - 1;
  char sign = (gridPower[last] > 0.0) ? '+' : ' ';

  /* Net usable battery energy above min_soc, computed from the latest SoC
   * reading so the dashboard always reflects the current state rather than a
   * stale value carried forward from a previous optimization slot. */
  if (t_wh_bat > 0 && min_soc >= 0 && min_soc < 100) {
    saved_wh =
        ((batterySoC[last] - (double)min_soc) * (double)t_wh_bat) / 100.0;
    if (saved_wh < 0.0) {
      saved_wh = 0.0;
    }
  }

  /* House load = sum of all consumers except the battery, taken directly from
   * the inverter's P_Load. The flow table stores load_consumer as Wh per
   * interval, so the newest row's value divided by its own interval length
   * (epoch delta to the previous row) yields instantaneous W. */
  double house_load_w = 0.0;
  bool have_flow = false;
  {
    sqlite3_stmt *flow_stmt = NULL;
    const char *sql_flow =
        "SELECT epoch, load_consumer FROM "
        "(SELECT epoch, load_consumer FROM flow ORDER BY epoch DESC LIMIT 2) "
        "ORDER BY epoch ASC;";
    if (sqlite3_prepare_v2(db, sql_flow, -1, &flow_stmt, NULL) == SQLITE_OK) {
      long flow_ep[2] = {0, 0};
      double flow_lc[2] = {0.0, 0.0};
      int n = 0;
      while (sqlite3_step(flow_stmt) == SQLITE_ROW && n < 2) {
        flow_ep[n] = (long)sqlite3_column_int64(flow_stmt, 0);
        flow_lc[n] = fabs(sqlite3_column_double(flow_stmt, 1));
        n++;
      }
      if (n >= 1 && (now - (time_t)flow_ep[n - 1]) <= 300) {
        if (n == 2 && flow_ep[1] > flow_ep[0] &&
            (flow_ep[1] - flow_ep[0]) <= 3600) {
          house_load_w =
              flow_lc[1] * 3600.0 / (double)(flow_ep[1] - flow_ep[0]);
          have_flow = true;
        } else {
          house_load_w = flow_lc[n - 1] * 60.0; /* assume 1-minute interval */
          have_flow = true;
        }
      }
      sqlite3_finalize(flow_stmt);
    }
  }

  /* Fallback when no flow telemetry is available: power balance from the
   * power table's watt readings (PV + import - export; note this still
   * includes battery charge/discharge) */
  if (!have_flow) {
    house_load_w = pvPower[last] + last_pwin_w - last_pwout_w;
  }
  if (house_load_w < 0.0)
    house_load_w = 0.0;

  int day_start_idx = (count_energy >= local_tm.tm_hour)
                          ? (count_energy - local_tm.tm_hour)
                          : 0;

  fprintf(f, "// Generated by Sunny (Cron) at %s\n\n", time_str);
  fprintf(f, "window.generatedAtTime = '%s';\n", time_str);
  fprintf(f, "window.currentMode = ");
  write_js_escaped_str(f, mode_str);
  fprintf(f, ";\n");
  fprintf(f, "window.overridePending = %s;\n", ovr_pending ? "true" : "false");
  fprintf(f, "window.overridePendingMode = ");
  write_js_escaped_str(f, ovr_pending_mode);
  fprintf(f, ";\n");
  fprintf(f, "window.overrideExpiresEpoch = %lld;\n",
          (long long)ovr_expires_epoch);
  fprintf(f, "window.pvPowerStatus = '☀️ %.0f W';\n", pvPower[last]);
  fprintf(f, "window.batteryStateStatus = '🔋 %.1f%%';\n", batterySoC[last]);
  fprintf(f, "window.consumptionStatus = '💰 %.2f ct';\n", gridRate[last]);
  fprintf(f, "window.gridInteractionStatus = '🌐 %c%.0f W';\n", sign,
          gridPower[last]);
  fprintf(f, "window.averageEnergyRateValue = %.2f;\n", medianRate / 10.0);
  fprintf(f, "window.currentDayStartIndex = %d;\n", day_start_idx);
  fprintf(f, "window.activeStorCtlMod = %d;\n", active_mod);
  fprintf(f, "window.activeOutWRte = %d;\n", active_out_w);
  fprintf(f, "window.activeRvrtTms = %d;\n", active_rvrt);
  fprintf(f, "window.savedReserveWh = %.1f;\n", saved_wh);
  fprintf(f, "window.houseLoadW = %.0f;\n\n", house_load_w);

  fprintf(f, "window.labels = [");
  for (int i = 0; i < count_power; i++) {
    int mins = (int)((now - timestamps[i]) / 60);
    if (mins < 0)
      mins = 0;
    fprintf(f, "'-%dm'%s", mins, (i < count_power - 1) ? ", " : "");
  }
  fprintf(f, "];\n");

  fprintf(f, "window.labels24h = [");
  for (int i = 0; i < count_energy; i++) {
    fprintf(f, "'-%dh'%s", count_energy - i,
            (i < count_energy - 1) ? ", " : "");
  }
  fprintf(f, "];\n\n");

  write_js_double_array(f, "batterySoC", batterySoC, count_power);
  write_js_double_array(f, "pvPower", pvPower, count_power);
  write_js_double_array(f, "loadConsumption", gridRate, count_power);
  write_js_double_array(f, "gridPower", gridPower, count_power);

  write_js_double_array(f, "energyRate", energyRate, count_energy);
  write_js_double_array(f, "pvEstimated", pvEstimated, count_energy);
  write_js_double_array(f, "pvProduced", pvProduced, count_energy);
  write_js_double_array(f, "sunGrad", sunGrad, count_energy);
  write_js_double_array(f, "gridTo", gridTo, count_energy);
  write_js_double_array(f, "gridFrom", gridFrom, count_energy);
  write_js_double_array(f, "akkuCharge", akkuCharge, count_energy);
  write_js_double_array(f, "akkuDischarge", akkuDischarge, count_energy);

  if (ring_count > 0) {
    char start_str[64] = "N/A";
    char end_str[64] = "N/A";
    struct tm tm_start, tm_end;

    if (localtime_r(&ring_start_epoch, &tm_start)) {
      strftime(start_str, sizeof(start_str), "%Y-%m-%d %H:%M", &tm_start);
    }
    if (localtime_r(&ring_end_epoch, &tm_end)) {
      strftime(end_str, sizeof(end_str), "%Y-%m-%d %H:%M", &tm_end);
    }

    fprintf(f, "\nwindow.ringStartDate = '%s';\n", start_str);
    fprintf(f, "window.ringEndDate = '%s';\n", end_str);

    fprintf(f, "window.ringLabels48h = [");
    for (int i = 0; i < ring_count; i++) {
      fprintf(f, "'%s'%s", ring_labels[i], (i < ring_count - 1) ? ", " : "");
    }
    fprintf(f, "];\n");
    write_js_double_array(f, "ringRates48h", ring_rates, ring_count);
    write_js_double_array(f, "ringPvForecast48h", ring_pv, ring_count);
    write_js_double_array(f, "ringDispatchW48h", ring_dispatch, ring_count);
  }

  if (c_loc != (locale_t)0) {
    uselocale(old_loc);
    freelocale(c_loc);
  }

  if (fflush(f) != 0 || fclose(f) != 0) {
    LOGERR("Failed to flush/close temporary export file: %s", tmp_path);
    unlink(tmp_path);
    return -1;
  }

  return rename(tmp_path, export_path);
}