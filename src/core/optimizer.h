/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file optimizer.h
 * @brief RAM predictive math, peak detection, and battery dispatch optimizer.
 */

#ifndef HEMS_OPTIMIZER_H
#define HEMS_OPTIMIZER_H

#include "../model/hems_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Maps any Unix epoch timestamp to its 48-hour circular buffer slot
 * index.
 *
 * Uses integer division `(epoch / 3600) % 48` so indexing is invariant to local
 * timezone or Daylight Saving Time (DST) transitions.
 *
 * @param epoch Unix timestamp in seconds (UTC).
 * @return Slot index in `[0, HEMS_BUFFER_SIZE - 1]`.
 */
static inline size_t hems_epoch_to_slot(time_t epoch) {
  int64_t hour_seq = (int64_t)epoch / 3600;
  int64_t mod = hour_seq % HEMS_BUFFER_SIZE;
  return (size_t)(mod < 0 ? mod + HEMS_BUFFER_SIZE : mod);
}

/**
 * @brief Aligns a Unix timestamp down to the exact start of its UTC hour.
 *
 * @param epoch Raw Unix timestamp.
 * @return Hour-aligned Unix timestamp (`epoch - (epoch % 3600)`).
 */
static inline time_t hems_align_hour(time_t epoch) {
  return epoch - (epoch % 3600);
}

/**
 * @brief Predicts hourly consumption in RAM from historical load buckets.
 *
 * Preserves the exact legacy mathematical formulation from
 * `db_query_energy_hour()` (and optional recency-weighted smoothing from
 * `db_query_prediction_hour()`), including the missing-data penalty
 * interpolation when `count < cfg->history`.
 *
 * @param history      In-memory historical load table loaded from SQLite
 * `energy`.
 * @param weekday      Target local weekday (`0` = Sunday .. `6` = Saturday).
 * @param local_hour   Target local hour (`0..23`).
 * @param cfg          System configuration (`history` limit and `max_energy`
 * floor).
 * @param use_weighted If true, applies linear recency weights `(limit - k +
 * 1)`.
 * @param out_consume  Pointer to receive predicted consumption [Wh, negative].
 * @return 0 on success, -1 if no historical samples exist for this bucket.
 */
int optimizer_predict_consumption(const hems_load_history_t *history,
                                  int32_t weekday, int32_t local_hour,
                                  const hems_config_t *cfg, bool use_weighted,
                                  float *out_consume);

/**
 * @brief Computes global min/max/mean, per-day medians, and normalized buy/sell
 * factors.
 *
 * Replaces `ctrl_rate_median()`, `db_get_rate()`, and `db_set_rate()`. Operates
 * purely in RAM over `[base_epoch, base_epoch + horizon_hours * 3600)`.
 *
 * Medians are partitioned by local calendar day (including earlier hours of the
 * current day still present in the 48h ring buffer) and written to each slot's
 * `average` field, keeping today's peak/off-peak threshold stable when next-day
 * spot prices arrive. Global `min`, `max`, `mean`, `buy`, and `sell` remain
 * horizon-wide so buy/sell weights stay comparable across midnight.
 *
 * @param state         In-memory HEMS state containing the 48h `ring` buffer.
 * @param base_epoch    Hour-aligned start epoch of the evaluation window.
 * @param horizon_hours Number of hours in the evaluation window (e.g., 24 or
 * 48).
 * @param cfg           System configuration (`max_avg` cap).
 * @return 0 on success, -1 if no valid rate slots exist in the window.
 */
int optimizer_compute_rate_stats(hems_state_t *state, time_t base_epoch,
                                 size_t horizon_hours,
                                 const hems_config_t *cfg);

/**
 * @brief Identifies contiguous peak price periods and aggregates energy/weight
 * sums.
 *
 * Replaces `get_peak()`, `ctrl_diff_sum()`, and `ctrl_rate_sum()`. Classifies
 * each slot as peak when `slot->rate > slot->average` (per-day median).
 *
 * @param state         In-memory HEMS state (reads `ring`, populates `peaks`).
 * @param base_epoch    Hour-aligned start epoch of the look-ahead window.
 * @param horizon_hours Number of hours to scan (e.g., 24).
 * @param cfg           System configuration (`forecast_weight`,
 * `compat_legacy_bounds`).
 * @return Number of contiguous peak periods detected.
 */
size_t optimizer_detect_peaks(hems_state_t *state, time_t base_epoch,
                              size_t horizon_hours, const hems_config_t *cfg);

/**
 * @brief Simulates multi-peak charging costs across upcoming off-peak valleys.
 *
 * Replaces `ctrl_simulation()`, `db_query_peak()`, and `db_rate_avg()`.
 * Evaluates up to 3 peaks ahead (`k`, `k+1`, `k+2`) and shifts 75% / 25% of
 * future peak consumption into the current pre-peak charging target if valley
 * rates make early charging cheaper.
 *
 * @param state           In-memory HEMS state.
 * @param base_epoch      Start epoch of the planning window.
 * @param cur_offset      Current hour offset relative to `base_epoch`.
 * @param inout_active_pd Active/upcoming peak period whose `sum_consume` may be
 * adjusted.
 * @return 1 if load shifting was evaluated, 0 otherwise.
 */
int optimizer_simulate_load_shift(const hems_state_t *state, time_t base_epoch,
                                  int32_t cur_offset,
                                  hems_peak_period_t *inout_active_pd);

/**
 * @brief Executes the full battery and heat-pump dispatch optimization in RAM.
 *
 * Replaces `db_get_control()`, `db_query_peak_data()`, `chk_saved_value()`,
 * `chk_charge_value()`, and `chk_discharge_value()`. Blends live PV telemetry
 * into the active hour (`off == 0`), accounts for net valley PV surplus, and
 * enforces a round-trip efficiency and battery wear gate before grid charging.
 *
 * @param state        In-memory HEMS state (reads `ring`/`peaks`, writes
 * `schedule`).
 * @param telemetry    Current hardware & sensor snapshot.
 * @param cfg          System configuration.
 * @param full_horizon If true (e.g. at 00:00), computes all `lookahead_hours`
 * slots; if false, computes and updates the current active slot.
 * @param comm_cb      Optional energy-community callback (may be NULL).
 * @param comm_ctx     User context pointer passed to `comm_cb`.
 * @return 0 on success, negative error code on failure.
 */
int optimizer_compute_schedule(hems_state_t *state,
                               const hems_telemetry_t *telemetry,
                               const hems_config_t *cfg, bool full_horizon,
                               hems_community_cb_t comm_cb, void *comm_ctx);

#ifdef __cplusplus
}
#endif

#endif /* HEMS_OPTIMIZER_H */