/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file dashboard.h
 * @brief Frontend dashboard JavaScript data exporter (`energy_data.js`).
 */

#ifndef HEMS_DASHBOARD_H
#define HEMS_DASHBOARD_H

#include <sqlite3.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Exports the last 60 minutes of power telemetry and 24 hours of energy
 *        history to a JavaScript file (`energy_data.js`) atomically.
 *
 * Writes to `<export_path>.tmp` and renames over `export_path` so web servers
 * never serve a partially written file.
 *
 * @param db          Open SQLite database handle.
 * @param export_path Target filesystem path for `energy_data.js`.
 * @param t_wh_bat    Total nominal battery capacity [Wh] from config.
 * @param min_soc     Minimum reserve SoC [%] from inverter/config.
 * @return 0 on success, -1 on query or file I/O error.
 */
int hems_export_dashboard_js(sqlite3 *db, const char *export_path,
                             int32_t t_wh_bat, int32_t min_soc);

#ifdef __cplusplus
}
#endif

#endif /* HEMS_DASHBOARD_H */