/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file optimizer.c
 * @brief Implementation of HEMS predictive math and rolling-horizon MPC
 *        battery dispatch control.
 *
 * Schedules battery charging, discharging, and Hold-SoC across the contiguous
 * rolling epoch horizon (crossing midnight without calendar-day splits) via a
 * zero-allocation exact Min-Cost Flow (MCF) solver, followed by SoC-feasible
 * flat-power valley spreading, discharge tier smoothing, and real-time safety
 * guards (max-grid hysteresis, 15-minute average demand shaving, and DHW
 * pre-heating).
 */

#include "optimizer.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef HEMS_ROUND_TRIP_EFF
#define HEMS_ROUND_TRIP_EFF 0.85f /* AC/hybrid LFP round-trip efficiency */
#endif

#ifndef HEMS_BATTERY_WEAR_EUR_MWH
#define HEMS_BATTERY_WEAR_EUR_MWH                                              \
  5.0f /* Marginal LFP cycle wear in EUR/MWh (5.0 = 0.5 ct/kWh; RTE loss is    \
          modeled separately via round_trip_eff) */
#endif

#ifndef HEMS_CHEAP_BAND_EUR_MWH
#define HEMS_CHEAP_BAND_EUR_MWH                                                \
  5.0f /* Price band (0.5 ct/kWh) for merit-order charging/discharging */
#endif

#ifndef HEMS_HOLD_SPREAD_EUR_MWH
#define HEMS_HOLD_SPREAD_EUR_MWH                                               \
  10.0f /* Min peak-vs-valley spread (1.0 ct/kWh) to hold existing SoC */
#endif

#define HEMS_DEMAND_BUCKET_S 900.0f /* 15-minute billing window */
#define HEMS_DEMAND_SHAVE_MARGIN_W                                             \
  400.0f /* Start shaving at 8600 W for 9000 W cap */
#define HEMS_DEMAND_COMP_MARGIN_W                                              \
  1000.0f /* Keep >= 1 kW headroom when compensating */
#define HEMS_DEMAND_MIN_COMP_W 300.0f /* Avoid micro-charging chatter */

/* ========================================================================== *
 * Internal Helpers                                                           *
 * ========================================================================== */

/**
 * @brief Clamps a charging power value to `[-max_charge, 0]` (SunSpec negative
 * OutWRte).
 *
 * Exact port of legacy `chk_charge_value()`.
 */
static void clamp_charge_power(int16_t *val, int32_t max_charge) {
  int32_t v = *val;
  if (v < 0) {
    v = -v;
  }
  if (v > max_charge) {
    v = max_charge;
  }
  *val = (int16_t)(-v);
}

/**
 * @brief Clamps a discharging power value to `[0, max_discharge]` (SunSpec
 * positive OutWRte).
 *
 * Exact port of legacy `chk_discharge_value()`.
 */
static void clamp_discharge_power(int16_t *val, int32_t max_discharge) {
  int32_t v = *val;
  if (v < 0) {
    v = -v;
  }
  if (v > max_discharge) {
    v = max_discharge;
  }
  *val = (int16_t)v;
}

/**
 * @brief Retrieves a slot pointer at `base_epoch + offset_hours * 3600`.
 */
static const hems_slot_t *get_slot_at_offset(const hems_state_t *state,
                                             time_t base_epoch,
                                             int32_t offset_hours) {
  time_t target_epoch = base_epoch + ((time_t)offset_hours * 3600);
  size_t idx = hems_epoch_to_slot(target_epoch);
  const hems_slot_t *slot = &state->ring[idx];
  if (!slot->valid || slot->epoch_hour != target_epoch) {
    return NULL;
  }
  return slot;
}

/**
 * @brief Sums `consume`, weighted `produce`, `buy`, `sell`, and `diff` across a
 * window.
 *
 * When `use_sql_gt_le` is true, replicates the exact legacy SQL filter
 * `WHERE hour > f AND hour <= t` (`(from_off, to_off]`). Otherwise uses
 * half-open `[from_off, to_off)`.
 */
static void sum_window_metrics(const hems_state_t *state, time_t base_epoch,
                               int32_t from_off, int32_t to_off,
                               float forecast_weight_ratio, bool use_sql_gt_le,
                               float *out_consume, float *out_produce,
                               float *out_buy, float *out_sell,
                               float *out_neg_diff) {
  float s_cons = 0.0f;
  float s_prod = 0.0f;
  float s_buy = 0.0f;
  float s_sell = 0.0f;
  float s_diff = 0.0f;

  if (to_off > from_off) {
    int32_t start = use_sql_gt_le ? (from_off + 1) : from_off;
    int32_t end = use_sql_gt_le ? (to_off + 1) : to_off;

    for (int32_t off = start; off < end; off++) {
      const hems_slot_t *slot = get_slot_at_offset(state, base_epoch, off);
      if (!slot) {
        continue;
      }
      float weighted_prod = slot->produce * forecast_weight_ratio;

      s_cons += slot->consume;
      s_prod += weighted_prod;
      s_buy += slot->buy;
      s_sell += slot->sell;

      /* Legacy ctrl_diff_sum: SUM(consume + produce) WHERE (consume + produce)
       * < 0 */
      float diff = slot->consume + weighted_prod;
      if (diff < 0.0f) {
        s_diff += diff;
      }
    }
  }

  if (out_consume)
    *out_consume = s_cons;
  if (out_produce)
    *out_produce = s_prod;
  if (out_buy)
    *out_buy = s_buy;
  if (out_sell)
    *out_sell = s_sell;
  if (out_neg_diff)
    *out_neg_diff = s_diff;
}

/**
 * @brief Computes the arithmetic mean of `rate` over `[from_off, to_off)` or
 * `(from_off, to_off]` when `use_sql_gt_le` is true.
 */
static int avg_rate_in_range(const hems_state_t *state, time_t base_epoch,
                             int32_t from_off, int32_t to_off,
                             bool use_sql_gt_le, float *out_avg) {
  if (to_off <= from_off) {
    *out_avg = 0.0f;
    return -1;
  }

  int32_t start = use_sql_gt_le ? (from_off + 1) : from_off;
  int32_t end = use_sql_gt_le ? (to_off + 1) : to_off;

  float sum = 0.0f;
  size_t count = 0;

  for (int32_t off = start; off < end; off++) {
    const hems_slot_t *slot = get_slot_at_offset(state, base_epoch, off);
    if (slot) {
      sum += slot->rate;
      count++;
    }
  }

  if (count == 0) {
    *out_avg = 0.0f;
    return -1;
  }

  *out_avg = sum / (float)count;
  return 0;
}

/**
 * @brief Checks if `cur_off` is the first off-peak slot immediately following
 * any peak.
 *
 * Port of `ctrl_is_first_offpeak()`.
 */
static bool is_first_offpeak_slot(int32_t cur_off,
                                  const hems_peak_period_t peaks[],
                                  size_t peak_count) {
  for (size_t i = 0; i < peak_count; i++) {
    if (peaks[i].end_offset > 0 && cur_off == peaks[i].end_offset) {
      return true;
    }
  }
  return false;
}

/**
 * @brief Checks if `cur_off` is the first slot of any peak period.
 *
 * Port of `ctrl_is_first_peak()`.
 */
static bool is_first_peak_slot(int32_t cur_off,
                               const hems_peak_period_t peaks[],
                               size_t peak_count) {
  for (size_t i = 0; i < peak_count; i++) {
    if (peaks[i].end_offset > 0 && cur_off == peaks[i].start_offset) {
      return true;
    }
  }
  return false;
}

/**
 * @brief Evaluates tracked battery `saved` energy across hours/sub-hour
 * intervals.
 *
 * Port of `chk_saved_value()`.
 */
static double resolve_saved_energy(bool is_single_step, int32_t cur_off,
                                   int32_t local_hour, int32_t local_minute,
                                   time_t cur_epoch, double bat_netto_wh,
                                   const hems_state_t *state) {
  size_t cur_slot = hems_epoch_to_slot(cur_epoch);
  size_t prev_slot = hems_epoch_to_slot(cur_epoch - 3600);

  bool boundary_transition =
      (local_hour == 0) ||
      is_first_offpeak_slot(cur_off, state->peaks, state->peak_count) ||
      is_first_peak_slot(cur_off, state->peaks, state->peak_count);

  if (boundary_transition) {
    if (local_minute == 0) {
      return bat_netto_wh;
    }
    /* Sub-hour tick during boundary hour: keep the value saved at minute 0
     * if already non-zero, otherwise initialize to current bat_netto_wh */
    if (state->schedule[cur_slot].epoch_hour == cur_epoch &&
        state->schedule[cur_slot].saved_wh > 0.0) {
      return state->schedule[cur_slot].saved_wh;
    }
    return bat_netto_wh;
  }

  /* Non-boundary hour: preserve the current slot's saved_wh if already set,
   * otherwise carry forward from the previous hour's slot */
  if (is_single_step && state->schedule[cur_slot].epoch_hour == cur_epoch &&
      state->schedule[cur_slot].saved_wh > 0.0) {
    return state->schedule[cur_slot].saved_wh;
  }

  if (cur_off > 0 ||
      state->schedule[prev_slot].epoch_hour == (cur_epoch - 3600)) {
    if (state->schedule[prev_slot].epoch_hour == (cur_epoch - 3600) &&
        state->schedule[prev_slot].saved_wh > 0.0) {
      return state->schedule[prev_slot].saved_wh;
    }
  }

  return bat_netto_wh;
}

/**
 * @brief Computes the active sub-hour evaluation duration in hours and seconds.
 *
 * Takes both `cfg->interval_min` (e.g. 0, 5, 10, 15, 20, 30) and the remaining
 * fraction of the current clock hour into account so SunSpec revert timers and
 * energy integrations match the control loop cadence.
 */
static void compute_slot_timing(int32_t local_minute, int32_t interval_min,
                                bool is_first_slot, float *out_rem_hour_frac,
                                float *out_step_hours, uint16_t *out_rvrt_tms) {
  float rem_min = is_first_slot ? (float)(60 - (local_minute % 60)) : 60.0f;
  if (rem_min <= 0.0f || rem_min > 60.0f) {
    rem_min = 60.0f;
  }

  float rem_hour_frac = rem_min / 60.0f;
  float step_min = rem_min;

  if (is_first_slot && interval_min > 0 && (float)interval_min < rem_min) {
    step_min = (float)interval_min;
  }

  if (out_rem_hour_frac) {
    *out_rem_hour_frac = rem_hour_frac;
  }
  if (out_step_hours) {
    *out_step_hours = step_min / 60.0f;
  }
  if (out_rvrt_tms) {
    /* Add a small 30s grace buffer when running on sub-hour intervals so the
     * inverter does not revert right before the next control tick arrives. */
    float rvrt_sec = step_min * 60.0f;
    if (interval_min > 0 && step_min < rem_min) {
      rvrt_sec += 30.0f;
    }
    if (rvrt_sec > 3600.0f) {
      rvrt_sec = 3600.0f;
    }
    *out_rvrt_tms = (uint16_t)lroundf(rvrt_sec);
  }
}

/* ========================================================================== *
 * Public Optimizer API Implementation                                        *
 * ========================================================================== */

int optimizer_predict_consumption(const hems_load_history_t *history,
                                  int32_t weekday, int32_t local_hour,
                                  const hems_config_t *cfg, bool use_weighted,
                                  float *out_consume) {
  if (!history || !cfg || !out_consume || weekday < 0 || weekday > 6 ||
      local_hour < 0 || local_hour > 23) {
    return -1;
  }

  /* Legacy look-ahead shift: use hour + 1 for hours 0..22 */
  int32_t query_hour = (local_hour < 23) ? (local_hour + 1) : local_hour;
  int32_t limit = cfg->history;
  if (limit <= 0) {
    limit = 1;
  }
  if (limit > HEMS_MAX_HISTORY_DEPTH) {
    limit = HEMS_MAX_HISTORY_DEPTH;
  }

  uint8_t avail = history->count[weekday][query_hour];
  int32_t count = 0;
  float weighted_sum = 0.0f;
  float weight_total = 0.0f;

  for (uint8_t i = 0; i < avail && count < limit; i++) {
    float sample = history->samples[weekday][query_hour][i];
    /* Legacy filter: load_consumer > cfg->max_energy (both are negative) */
    if (sample < 0.0f && sample > (float)cfg->max_energy) {
      int32_t recency = count + 1;
      float w = use_weighted ? (float)(limit - recency + 1) : 1.0f;
      weighted_sum += sample * w;
      weight_total += w;
      count++;
    }
  }

  if (count == 0 || weight_total <= 0.0f) {
    *out_consume = 0.0f;
    return -1;
  }

  float average = weighted_sum / weight_total;

  if (count == limit) {
    *out_consume = average;
  } else {
    /* Legacy missing-data fallback penalty */
    *out_consume =
        average + ((float)((limit - count) * cfg->max_energy) / (float)limit);
  }

  return 0;
}

/* Safe float comparator to prevent integer truncation bugs in qsort */
static int compare_floats_safe(const void *a, const void *b) {
  float fa = *(const float *)a;
  float fb = *(const float *)b;
  if (fa < fb)
    return -1;
  if (fa > fb)
    return 1;
  return 0;
}

/**
 * @brief Sorts an array of rates in-place and returns the capped median.
 *
 * Matches the SQLite window median query:
 * `WHERE row_num IN ((total_rows + 1) / 2, (total_rows + 2) / 2)`.
 */
static float compute_median_sorted(float *arr, size_t n, float max_avg) {
  if (n == 0) {
    return 0.0f;
  }
  qsort(arr, n, sizeof(float), compare_floats_safe);
  size_t mid1 = (n - 1) / 2;
  size_t mid2 = n / 2;
  float med = 0.5f * (arr[mid1] + arr[mid2]);
  return (med > max_avg) ? max_avg : med;
}

int optimizer_compute_rate_stats(hems_state_t *state, time_t base_epoch,
                                 size_t horizon_hours,
                                 const hems_config_t *cfg) {
  if (!state || !cfg || horizon_hours == 0 ||
      horizon_hours > HEMS_BUFFER_SIZE) {
    return -1;
  }

  /* Up to 3 local calendar days can appear in a 48h rolling window */
  float day_rates[3][HEMS_BUFFER_SIZE];
  size_t day_counts[3] = {0, 0, 0};
  int32_t slot_day[HEMS_BUFFER_SIZE];

  size_t valid_count = 0;
  float min_rate = FLT_MAX;
  float max_rate = -FLT_MAX;
  double sum_rate = 0.0;

  /* 1. Include earlier hours of "today" still in the ring buffer so today's
   *    median stays anchored even in the late evening (e.g., 21:00-23:00). */
  const hems_slot_t *base_slot = get_slot_at_offset(state, base_epoch, 0);
  if (base_slot && base_slot->local_hour > 0) {
    int32_t cur_lh = base_slot->local_hour;
    for (int32_t back = 1; back <= cur_lh && back < HEMS_BUFFER_SIZE; back++) {
      const hems_slot_t *prev = get_slot_at_offset(state, base_epoch, -back);
      if (!prev || prev->local_hour >= cur_lh) {
        break;
      }
      day_rates[0][day_counts[0]++] = prev->rate;
    }
  }

  /* 2. Scan forward horizon, tracking local calendar day rollovers */
  int32_t cur_day = 0;
  int32_t prev_lh = -1;

  for (size_t h = 0; h < horizon_hours; h++) {
    slot_day[h] = -1;
    time_t slot_epoch = base_epoch + ((time_t)h * 3600);
    size_t idx = hems_epoch_to_slot(slot_epoch);
    hems_slot_t *slot = &state->ring[idx];

    if (!slot->valid || slot->epoch_hour != slot_epoch) {
      continue;
    }

    if (prev_lh >= 0 && slot->local_hour < prev_lh && cur_day < 2) {
      cur_day++;
    }
    prev_lh = slot->local_hour;
    slot_day[h] = cur_day;

    float r = slot->rate;
    if (day_counts[cur_day] < HEMS_BUFFER_SIZE) {
      day_rates[cur_day][day_counts[cur_day]++] = r;
    }

    sum_rate += (double)r;
    if (r < min_rate)
      min_rate = r;
    if (r > max_rate)
      max_rate = r;
    valid_count++;
  }

  if (valid_count == 0) {
    return -1;
  }

  float mean_rate = (float)(sum_rate / (double)valid_count);
  float day_medians[3] = {0.0f, 0.0f, 0.0f};
  for (int d = 0; d < 3; d++) {
    if (day_counts[d] > 0) {
      day_medians[d] =
          compute_median_sorted(day_rates[d], day_counts[d], cfg->max_avg);
    }
  }

  state->window_min_rate = min_rate;
  state->window_max_rate = max_rate;
  state->window_mean_rate = mean_rate;
  state->window_median_rate =
      day_medians[0]; /* Keep dashboard anchored to today */

  float denom_buy = mean_rate - min_rate;
  float denom_sell = max_rate - mean_rate;

  for (size_t h = 0; h < horizon_hours; h++) {
    if (slot_day[h] < 0) {
      continue;
    }
    time_t slot_epoch = base_epoch + ((time_t)h * 3600);
    size_t idx = hems_epoch_to_slot(slot_epoch);
    hems_slot_t *slot = &state->ring[idx];

    float buy = (fabsf(denom_buy) > 1e-6f)
                    ? (1.0f + ((mean_rate - slot->rate) / denom_buy))
                    : 1.0f;
    float sell = (fabsf(denom_sell) > 1e-6f)
                     ? (1.0f + ((slot->rate - mean_rate) / denom_sell))
                     : 1.0f;

    slot->buy = (buy < 0.0f) ? 0.0f : buy;
    slot->sell = (sell < 0.0f) ? 0.0f : sell;
    slot->average = day_medians[slot_day[h]]; /* Per-day median */
  }

  return 0;
}

size_t optimizer_detect_peaks(hems_state_t *state, time_t base_epoch,
                              size_t horizon_hours, const hems_config_t *cfg) {
  if (!state || !cfg || horizon_hours == 0) {
    return 0;
  }

  memset(state->peaks, 0, sizeof(state->peaks));
  state->peak_count = 0;

  int32_t peak_offsets[HEMS_BUFFER_SIZE];
  int32_t peak_local_hours[HEMS_BUFFER_SIZE];
  size_t num_peak_hours = 0;

  for (size_t h = 0; h < horizon_hours && h < HEMS_BUFFER_SIZE; h++) {
    const hems_slot_t *slot = get_slot_at_offset(state, base_epoch, (int32_t)h);
    if (slot && slot->rate > slot->average) {
      peak_offsets[num_peak_hours] = (int32_t)h;
      peak_local_hours[num_peak_hours] = slot->local_hour;
      num_peak_hours++;
    }
  }

  /* Port of get_peak() contiguous grouping logic:
   * Note that in legacy get_peak(), `p[0]` remains (0,0) if the first peak
   * starts after hour 0, and `j` increments before assigning `p[j]`. */
  size_t j = 0;
  state->peaks[0].start_offset = 0;
  state->peaks[0].end_offset = 0;
  state->peaks[0].legacy_from_hour = 0;
  state->peaks[0].legacy_to_hour = 0;

  for (size_t i = 0; i < num_peak_hours; i++) {
    int32_t off = peak_offsets[i];
    int32_t lh = peak_local_hours[i];

    if (state->peaks[j].end_offset == off && (i > 0 || off == 0)) {
      state->peaks[j].end_offset = off + 1;
      if (cfg->compat_legacy_bounds && state->peaks[j].end_offset > 23) {
        state->peaks[j].end_offset = 23;
      }
      state->peaks[j].legacy_to_hour = lh + 1;
      if (state->peaks[j].legacy_to_hour > 23) {
        state->peaks[j].legacy_to_hour = 23;
      }
    } else {
      j++;
      if (j >= HEMS_BUFFER_SIZE) {
        break;
      }
      state->peaks[j].start_offset = off;
      state->peaks[j].end_offset = off + 1;
      state->peaks[j].legacy_from_hour = lh;
      state->peaks[j].legacy_to_hour =
          (lh + 1 > 23 && cfg->compat_legacy_bounds) ? 23 : (lh + 1);
    }
  }

  size_t total_entries = (num_peak_hours > 0) ? (j + 1) : 0;
  float weight_ratio = (float)cfg->forecast_weight / 100.0f;

  /* Because `[start_offset, end_offset)` is already a half-open interval,
   * only apply the `(start, end]` SQL shift if `compat_legacy_bounds` is
   * enabled. */
  for (size_t i = 0; i < total_entries; i++) {
    hems_peak_period_t *pk = &state->peaks[i];
    if (pk->start_offset < pk->end_offset) {
      sum_window_metrics(state, base_epoch, pk->start_offset, pk->end_offset,
                         weight_ratio, cfg->compat_legacy_bounds,
                         &pk->sum_consume, &pk->sum_produce, &pk->sum_buy,
                         &pk->sum_sell, &pk->sum_diff);
    }
  }

  state->peak_count = total_entries;
  return total_entries;
}

static int simulate_load_shift_internal(const hems_state_t *state,
                                        time_t base_epoch, int32_t cur_offset,
                                        hems_peak_period_t *inout_active_pd,
                                        float *out_shifted_wh,
                                        float *out_target_peak_rate,
                                        bool *out_has_target_rate) {
  if (out_shifted_wh)
    *out_shifted_wh = 0.0f;
  if (out_has_target_rate)
    *out_has_target_rate = false;

  if (!state || !inout_active_pd || state->peak_count == 0) {
    return 0;
  }

  hems_sim_entry_t sim[HEMS_BUFFER_SIZE];
  memset(sim, 0, sizeof(sim));
  size_t lgth = 0;

  /* 1. Filter upcoming peaks where start_offset > cur_offset */
  for (size_t i = 0; i < state->peak_count; i++) {
    const hems_peak_period_t *pk = &state->peaks[i];
    if (pk->end_offset > 0 && pk->start_offset > cur_offset) {
      sim[lgth].start_offset = pk->start_offset;
      sim[lgth].end_offset = pk->end_offset;
      sim[lgth].diff = (pk->sum_diff < 0.0f) ? pk->sum_diff : pk->sum_consume;
      lgth++;
    }
  }

  if (lgth == 0) {
    return 0;
  }

  /* 2. Compute off-peak valley average rates preceding each upcoming peak.
   * Each valley spans `[valley_start, sim[i].start_offset)`. */
  int32_t valley_start = cur_offset;
  for (size_t i = 0; i < state->peak_count; i++) {
    const hems_peak_period_t *pk = &state->peaks[i];
    if (pk->end_offset > 0 && pk->end_offset <= sim[0].start_offset) {
      if (pk->end_offset > valley_start) {
        valley_start = pk->end_offset;
      }
    }
  }

  for (size_t i = 0; i < lgth; i++) {
    float avgrate = 0.0f;
    (void)avg_rate_in_range(state, base_epoch, valley_start,
                            sim[i].start_offset, false, &avgrate);
    sim[i].avgrate = avgrate;
    valley_start = sim[i].end_offset;
  }

  /* 3. Compute charging cost matrix for peak i, i+1, i+2 */
  for (size_t i = 0; i < lgth; i++) {
    sim[i].costs[0] = ceil(
        -(((double)sim[i].avgrate / 10.0) * ((double)sim[i].diff / 1000.0)));
    if ((i + 1) < lgth) {
      sim[i].costs[1] = ceil(-(((double)sim[i].avgrate / 10.0) *
                               ((double)sim[i + 1].diff / 1000.0)));
    }
    if ((i + 2) < lgth) {
      sim[i].costs[2] = ceil(-(((double)sim[i].avgrate / 10.0) *
                               ((double)sim[i + 2].diff / 1000.0)));
    }
  }

  /* 4. Shift 75% (peak+1) and 25% (peak+2) demand into the active valley
   * (sim[0]) if the current valley is cheaper than the valleys immediately
   * preceding peak+1 or peak+2. */
  if (cur_offset < sim[0].start_offset && inout_active_pd->sum_consume < 0.0f) {
    inout_active_pd->is_peak = false;

    float shifted_wh = 0.0f;
    float rate_num = 0.0f;
    float rate_den = 0.0f;

    float peak0_avg = 0.0f;
    if (sim[0].diff < 0.0f &&
        avg_rate_in_range(state, base_epoch, sim[0].start_offset,
                          sim[0].end_offset, false, &peak0_avg) == 0) {
      float w0 = -sim[0].diff;
      rate_num += w0 * peak0_avg;
      rate_den += w0;
    }

    if (lgth > 1 && sim[0].costs[1] < sim[1].costs[0]) {
      float shift1 = sim[1].diff * 0.75f;
      inout_active_pd->sum_consume += shift1;
      shifted_wh += shift1;
      float peak1_avg = 0.0f;
      if (shift1 < 0.0f &&
          avg_rate_in_range(state, base_epoch, sim[1].start_offset,
                            sim[1].end_offset, false, &peak1_avg) == 0) {
        rate_num += (-shift1) * peak1_avg;
        rate_den += (-shift1);
      }
    }
    if (lgth > 2 && sim[0].costs[2] < sim[2].costs[0]) {
      float shift2 = sim[2].diff * 0.25f;
      inout_active_pd->sum_consume += shift2;
      shifted_wh += shift2;
      float peak2_avg = 0.0f;
      if (shift2 < 0.0f &&
          avg_rate_in_range(state, base_epoch, sim[2].start_offset,
                            sim[2].end_offset, false, &peak2_avg) == 0) {
        rate_num += (-shift2) * peak2_avg;
        rate_den += (-shift2);
      }
    }

    if (out_shifted_wh)
      *out_shifted_wh = shifted_wh;
    if (rate_den > 0.0f) {
      if (out_target_peak_rate)
        *out_target_peak_rate = rate_num / rate_den;
      if (out_has_target_rate)
        *out_has_target_rate = true;
    }
    return 1;
  }

  return 0;
}

int optimizer_simulate_load_shift(const hems_state_t *state, time_t base_epoch,
                                  int32_t cur_offset,
                                  hems_peak_period_t *inout_active_pd) {
  return simulate_load_shift_internal(state, base_epoch, cur_offset,
                                      inout_active_pd, NULL, NULL, NULL);
}

/**
 * @brief Finds the active or next upcoming peak period for `cur_offset`.
 *
 * Exact port of `ctrl_find_peak()`.
 */
static bool find_active_or_next_peak(const hems_state_t *state,
                                     int32_t cur_offset,
                                     hems_peak_period_t *out_pd) {
  memset(out_pd, 0, sizeof(*out_pd));

  for (size_t i = 0; i < state->peak_count; i++) {
    const hems_peak_period_t *p = &state->peaks[i];
    if (p->end_offset <= 0) {
      continue;
    }

    *out_pd = *p;
    /* In legacy db_query_peak_data(), `SELECT _from, _to, diff, buy, sell FROM
     * peak` maps the `diff` column directly into `pd->sum_consume`! */
    if (p->sum_diff < 0.0f) {
      out_pd->sum_consume = p->sum_diff;
    }
    out_pd->is_peak = false;

    if (cur_offset >= p->start_offset && cur_offset < p->end_offset) {
      out_pd->is_peak = true;
      return true;
    }
    if (cur_offset < p->start_offset && cur_offset < p->end_offset) {
      out_pd->is_peak = false;
      return true;
    }
  }

  return false;
}

/* ========================================================================== *
 * Rolling-Horizon Exact Min-Cost Flow MPC Solver                             *
 * ========================================================================== */

/**
 * @brief `qsort()` comparator ordering `mpc_slot_order_t` entries by raw spot
 *        price ascending, breaking ties chronologically by slot index.
 *
 * @param a Pointer to first `mpc_slot_order_t`.
 * @param b Pointer to second `mpc_slot_order_t`.
 * @return `-1` if `a < b`, `+1` if `a > b`, `0` if equal.
 */
static int compare_mpc_slot_order_asc(const void *a, const void *b) {
  const mpc_slot_order_t *sa = (const mpc_slot_order_t *)a;
  const mpc_slot_order_t *sb = (const mpc_slot_order_t *)b;
  if (sa->rate < sb->rate)
    return -1;
  if (sa->rate > sb->rate)
    return 1;
  if (sa->idx < sb->idx)
    return -1;
  if (sa->idx > sb->idx)
    return 1;
  return 0;
}

/**
 * @brief Initializes a static-allocation Min-Cost Flow residual graph.
 *
 * @param g         Graph structure to reset.
 * @param num_nodes Number of active vertices (`<= MPC_MAX_NODES`).
 */
static void mpc_graph_init(mpc_graph_t *g, int num_nodes) {
  g->edge_count = 0;
  for (int i = 0; i < num_nodes; i++) {
    g->head[i] = -1;
  }
}

/**
 * @brief Inserts a directed forward edge `(u -> v)` and its paired
 *        zero-capacity reverse residual edge `(v -> u)` at `fwd ^ 1`.
 *
 * @param g    Target flow graph.
 * @param u    Source vertex index.
 * @param v    Destination vertex index.
 * @param cap  Forward capacity [Wh].
 * @param cost Unit flow cost [EUR/MWh] (reverse edge receives `-cost`).
 * @return Index of the forward edge in `g->edges[]`, or `-1` if the static
 *         edge pool (`MPC_MAX_EDGES`) would overflow.
 */
static int mpc_add_edge(mpc_graph_t *g, int u, int v, float cap, float cost) {
  if (g->edge_count + 2 > MPC_MAX_EDGES) {
    return -1;
  }
  int fwd = g->edge_count++;
  g->edges[fwd].to = v;
  g->edges[fwd].next = g->head[u];
  g->edges[fwd].cap = cap;
  g->edges[fwd].orig_cap = cap;
  g->edges[fwd].cost = cost;
  g->head[u] = fwd;

  int rev = g->edge_count++;
  g->edges[rev].to = u;
  g->edges[rev].next = g->head[v];
  g->edges[rev].cap = 0.0f;
  g->edges[rev].orig_cap = 0.0f;
  g->edges[rev].cost = -cost;
  g->head[v] = rev;

  return fwd;
}

/**
 * @brief Forward-simulates the physical battery state-of-charge trajectory.
 *
 * Clamps energy to `[0, max_cap_wh]` at every hourly boundary so excess PV
 * beyond battery capacity is treated as grid export (spill).
 *
 * @param n          Number of horizon slots (`0 .. HEMS_BUFFER_SIZE`).
 * @param e0         Initial usable battery energy at slot 0 [Wh].
 * @param max_cap_wh Usable battery capacity above `min_soc` [Wh].
 * @param surplus_wh Per-slot net PV surplus array [Wh, >= 0].
 * @param chg_wh     Per-slot planned grid-charge energy array [Wh, >= 0].
 * @param dis_wh     Per-slot planned battery discharge energy array [Wh, >= 0].
 * @param out_soc    Output SoC boundary array of length `n + 1` [Wh].
 */
static void mpc_sim_soc(int32_t n, float e0, float max_cap_wh,
                        const float surplus_wh[], const float chg_wh[],
                        const float dis_wh[], float out_soc[]) {
  float e = e0;
  if (e < 0.0f) {
    e = 0.0f;
  } else if (e > max_cap_wh) {
    e = max_cap_wh;
  }
  out_soc[0] = e;

  for (int32_t t = 0; t < n; t++) {
    e = out_soc[t] + surplus_wh[t] + chg_wh[t] - dis_wh[t];
    if (e < 0.0f) {
      e = 0.0f;
    } else if (e > max_cap_wh) {
      e = max_cap_wh;
    }
    out_soc[t + 1] = e;
  }
}

/**
 * @brief Solves the global minimum-cost battery schedule across the full
 *        rolling epoch horizon `[0, plan->count)`.
 *
 * Executes three deterministic passes with zero heap allocation:
 *  1. **Exact Min-Cost Flow (SPFA Successive Shortest Augmenting Path):**
 *     Models initial SoC (`e0`) and PV surplus at cost `0`, grid charging at
 *     marginal cost `max(0.01, rate / rte + wear)`, battery carry-over edges
 *     `t -> t + 1` capped at `max_cap_wh` with tie-breaker cost
 *     `MPC_CARRY_EPS_EUR_MWH`, and discharging at value `-rate`. No synthetic
 *     terminal salvage edge is added, so Hold-SoC is only triggered by real,
 *     observed future slots inside the horizon (negative spot prices still
 *     never discharge because `-rate[t] >= 0`).
 *  2. **SoC-Feasible Flat-Power Valley Spreading:**
 *     Distributes total grid-charge energy inside each non-discharging valley
 *     evenly across all profitable slots within `cheap_band` of the tier
 *     minimum, committing the spread only if `mpc_sim_soc()` confirms identical
 *     end-of-valley SoC (no extra PV spill).
 *  3. **Merit-Preserving Discharge Tier Smoothing:**
 *     Pulls forward discharge energy from the cheapest eligible future slot
 *     whose spot price exceeds the current slot by at most
 *     `min(cheap_band, hold_spread)`, preventing Hold-SoC chatter for tiny
 *     spreads while preserving the highest-priced peak hours.
 *
 * @param plan            In/out horizon plan; caller populates `count`,
 *                        `hours`, `rate`, `pv_w`, `cons_w`; solver populates
 *                        `surplus_wh`, `deficit_wh`, `chg_cap_wh`,
 *                        `dis_cap_wh`, `chg_wh`, `dis_wh`, and `soc_wh`.
 * @param e0              Current usable battery energy above `min_soc` [Wh].
 * @param max_cap_wh      Usable battery capacity above `min_soc` [Wh].
 * @param max_charge_w    Inverter maximum charging power [W].
 * @param max_discharge_w Inverter maximum discharging power [W].
 * @param rte             Round-trip efficiency (`0.50 .. 1.00`).
 * @param wear            Battery cycle degradation cost [EUR/MWh].
 * @param cheap_band      Price band [EUR/MWh] for flat valley charge spreading.
 * @param hold_spread     Max price bump [EUR/MWh] smoothed before Hold-SoC.
 */
static void mpc_solve_horizon(mpc_plan_t *plan, float e0, float max_cap_wh,
                              float max_charge_w, float max_discharge_w,
                              float rte, float wear, float cheap_band,
                              float hold_spread) {
  int32_t n = plan->count;
  if (n <= 0 || n > HEMS_BUFFER_SIZE) {
    return;
  }

  for (int32_t t = 0; t < n; t++) {
    float net_wh = (plan->pv_w[t] + plan->cons_w[t]) * plan->hours[t];
    plan->surplus_wh[t] = (net_wh > 0.0f) ? net_wh : 0.0f;
    plan->deficit_wh[t] = (net_wh < 0.0f) ? (-net_wh) : 0.0f;
    plan->chg_cap_wh[t] = max_charge_w * plan->hours[t];
    plan->dis_cap_wh[t] =
        fminf(plan->deficit_wh[t], max_discharge_w * plan->hours[t]);
    plan->chg_wh[t] = 0.0f;
    plan->dis_wh[t] = 0.0f;
  }

  /* Pass 1: Exact Min-Cost Flow via Successive Shortest Augmenting Path.
   * No synthetic end-of-horizon salvage edge: Hold-SoC is only ever justified
   * by real observed future slots inside [0, n). */
  int src = (int)n + 1;
  int sink = (int)n + 2;
  int num_nodes = (int)n + 3;

  mpc_graph_t g;
  mpc_graph_init(&g, num_nodes);

  int chg_edge[HEMS_BUFFER_SIZE];
  int dis_edge[HEMS_BUFFER_SIZE];

  float init_e = fminf(fmaxf(e0, 0.0f), max_cap_wh);
  if (init_e > 0.5f) {
    (void)mpc_add_edge(&g, src, 0, init_e, 0.0f);
  }

  for (int32_t t = 0; t < n; t++) {
    chg_edge[t] = -1;
    dis_edge[t] = -1;

    if (plan->surplus_wh[t] > 0.5f) {
      (void)mpc_add_edge(&g, src, (int)t, plan->surplus_wh[t], 0.0f);
    }
    if (plan->chg_cap_wh[t] > 0.5f) {
      /* Keep grid-charge edge strictly > 0 so existing SoC and free PV (0.0)
       * always take precedence even during negative spot prices. */
      float edge_cost = fmaxf(0.01f, (plan->rate[t] / rte) + wear);
      chg_edge[t] =
          mpc_add_edge(&g, src, (int)t, plan->chg_cap_wh[t], edge_cost);
    }
    if (plan->dis_cap_wh[t] > 0.5f) {
      dis_edge[t] =
          mpc_add_edge(&g, (int)t, sink, plan->dis_cap_wh[t], -plan->rate[t]);
    }
    (void)mpc_add_edge(&g, (int)t, (int)t + 1, max_cap_wh,
                       MPC_CARRY_EPS_EUR_MWH);
  }

  for (int iter = 0; iter < MPC_MAX_SSP_ITERS; iter++) {
    float dist[MPC_MAX_NODES];
    int parent_u[MPC_MAX_NODES];
    int parent_e[MPC_MAX_NODES];
    bool in_q[MPC_MAX_NODES];
    int queue[MPC_MAX_NODES + 1];
    int q_cap = MPC_MAX_NODES + 1;

    for (int i = 0; i < num_nodes; i++) {
      dist[i] = FLT_MAX;
      parent_u[i] = -1;
      parent_e[i] = -1;
      in_q[i] = false;
    }

    int q_head = 0;
    int q_tail = 0;
    dist[src] = 0.0f;
    queue[q_tail++] = src;
    in_q[src] = true;

    while (q_head != q_tail) {
      int u = queue[q_head];
      q_head = (q_head + 1) % q_cap;
      in_q[u] = false;

      float du = dist[u];
      for (int e = g.head[u]; e != -1; e = g.edges[e].next) {
        if (g.edges[e].cap > 1e-3f) {
          int v = g.edges[e].to;
          float nd = du + g.edges[e].cost;
          if (nd < dist[v] - 1e-5f) {
            dist[v] = nd;
            parent_u[v] = u;
            parent_e[v] = e;
            if (!in_q[v]) {
              queue[q_tail] = v;
              q_tail = (q_tail + 1) % q_cap;
              in_q[v] = true;
            }
          }
        }
      }
    }

    if (dist[sink] >= -1e-3f) {
      break;
    }

    float flow = FLT_MAX;
    for (int v = sink; v != src; v = parent_u[v]) {
      int e = parent_e[v];
      if (e < 0) {
        flow = 0.0f;
        break;
      }
      if (g.edges[e].cap < flow) {
        flow = g.edges[e].cap;
      }
    }
    if (flow <= 1e-3f || flow >= FLT_MAX * 0.5f) {
      break;
    }

    for (int v = sink; v != src; v = parent_u[v]) {
      int e = parent_e[v];
      g.edges[e].cap -= flow;
      g.edges[e ^ 1].cap += flow;
    }
  }

  for (int32_t t = 0; t < n; t++) {
    if (chg_edge[t] >= 0) {
      float used = g.edges[chg_edge[t]].orig_cap - g.edges[chg_edge[t]].cap;
      plan->chg_wh[t] = (used > 0.5f) ? used : 0.0f;
    }
    if (dis_edge[t] >= 0) {
      float used = g.edges[dis_edge[t]].orig_cap - g.edges[dis_edge[t]].cap;
      plan->dis_wh[t] = (used > 0.5f) ? used : 0.0f;
    }
  }

  /* Pass 2: Flat-power valley charge spreading across cheap_band while
   * keeping every charging slot profitable at the margin and preserving exact
   * SoC feasibility (zero extra PV spill). */
  float soc_orig[HEMS_BUFFER_SIZE + 1];
  float soc_try[HEMS_BUFFER_SIZE + 1];
  float chg_try[HEMS_BUFFER_SIZE];

  int32_t t = 0;
  while (t < n) {
    if (plan->dis_wh[t] > 0.5f) {
      t++;
      continue;
    }
    int32_t vs = t;
    while (t < n && plan->dis_wh[t] <= 0.5f) {
      t++;
    }
    int32_t ve = t;

    float total_c = 0.0f;
    float min_r = FLT_MAX;
    float max_chg_r = -FLT_MAX;
    for (int32_t k = vs; k < ve; k++) {
      if (plan->rate[k] < min_r) {
        min_r = plan->rate[k];
      }
      if (plan->chg_wh[k] > 0.5f) {
        total_c += plan->chg_wh[k];
        if (plan->rate[k] > max_chg_r) {
          max_chg_r = plan->rate[k];
        }
      }
    }
    if (total_c <= 0.5f) {
      continue;
    }

    /* Marginal profitability ceiling: lowest-priced future discharged slot
     * served by this valley before the next charging valley. */
    float min_future_dis_r = FLT_MAX;
    for (int32_t k = ve; k < n; k++) {
      if (plan->chg_wh[k] > 0.5f) {
        break;
      }
      if (plan->dis_wh[k] > 0.5f && plan->rate[k] < min_future_dis_r) {
        min_future_dis_r = plan->rate[k];
      }
    }
    float prof_cap = (min_future_dis_r < FLT_MAX)
                         ? ((min_future_dis_r - wear) * rte)
                         : max_chg_r;
    float band_cap = fmaxf(max_chg_r, fminf(min_r + cheap_band, prof_cap));

    mpc_slot_order_t elig[HEMS_BUFFER_SIZE];
    int32_t elig_cnt = 0;
    for (int32_t k = vs; k < ve; k++) {
      if (plan->rate[k] <= band_cap + 1e-4f && plan->chg_cap_wh[k] > 0.5f) {
        elig[elig_cnt].idx = k;
        elig[elig_cnt].rate = plan->rate[k];
        elig_cnt++;
      }
    }
    if (elig_cnt <= 1) {
      continue;
    }

    qsort(elig, (size_t)elig_cnt, sizeof(mpc_slot_order_t),
          compare_mpc_slot_order_asc);

    memcpy(chg_try, plan->chg_wh, sizeof(chg_try));
    for (int32_t k = vs; k < ve; k++) {
      chg_try[k] = 0.0f;
    }

    float rem = total_c;
    int32_t ei = 0;
    while (ei < elig_cnt && rem > 0.5f) {
      float tier_max = elig[ei].rate + cheap_band;
      int32_t e_end = ei + 1;
      while (e_end < elig_cnt && elig[e_end].rate <= tier_max + 1e-4f) {
        e_end++;
      }

      bool active[HEMS_BUFFER_SIZE];
      for (int32_t j = ei; j < e_end; j++) {
        active[j] = true;
      }

      float tier_rem = rem;
      while (tier_rem > 0.5f) {
        float tot_h = 0.0f;
        for (int32_t j = ei; j < e_end; j++) {
          if (active[j]) {
            tot_h += plan->hours[elig[j].idx];
          }
        }
        if (tot_h <= 1e-4f) {
          break;
        }
        float target_w = tier_rem / tot_h;
        bool any_capped = false;
        for (int32_t j = ei; j < e_end; j++) {
          if (!active[j]) {
            continue;
          }
          int32_t k = elig[j].idx;
          if (target_w * plan->hours[k] >= plan->chg_cap_wh[k] - 1e-3f) {
            chg_try[k] = plan->chg_cap_wh[k];
            tier_rem -= plan->chg_cap_wh[k];
            rem -= plan->chg_cap_wh[k];
            active[j] = false;
            any_capped = true;
          }
        }
        if (!any_capped) {
          for (int32_t j = ei; j < e_end; j++) {
            if (active[j]) {
              int32_t k = elig[j].idx;
              chg_try[k] = target_w * plan->hours[k];
            }
          }
          rem -= tier_rem;
          tier_rem = 0.0f;
        }
      }

      ei = e_end;
    }

    mpc_sim_soc(n, init_e, max_cap_wh, plan->surplus_wh, plan->chg_wh,
                plan->dis_wh, soc_orig);
    mpc_sim_soc(n, init_e, max_cap_wh, plan->surplus_wh, chg_try, plan->dis_wh,
                soc_try);

    if (rem <= 1.0f && fabsf(soc_try[ve] - soc_orig[ve]) < 1.0f) {
      memcpy(plan->chg_wh, chg_try, sizeof(chg_try));
    }
  }

  /* Pass 3: Merit-preserving discharge tier smoothing.
   * Pulls forward discharge from the cheapest eligible future slot within
   * `smooth_band = min(cheap_band, hold_spread)` so minor price noise does not
   * trigger Hold-SoC while strictly preserving the highest-priced peak hours.
   */
  float smooth_band = fminf(cheap_band, hold_spread);
  mpc_sim_soc(n, init_e, max_cap_wh, plan->surplus_wh, plan->chg_wh,
              plan->dis_wh, plan->soc_wh);

  if (smooth_band > 1e-4f) {
    for (int32_t i = 0; i < n; i++) {
      if (plan->chg_wh[i] > 0.5f ||
          (plan->dis_cap_wh[i] - plan->dis_wh[i]) <= 0.5f) {
        continue;
      }
      if ((plan->soc_wh[i] - plan->dis_wh[i]) <= 0.5f) {
        continue;
      }

      mpc_slot_order_t donors[HEMS_BUFFER_SIZE];
      int32_t donor_cnt = 0;
      for (int32_t k = i + 1; k < n; k++) {
        if (plan->chg_wh[k] > 0.5f) {
          break;
        }
        if (plan->dis_wh[k] > 0.5f &&
            plan->rate[k] <= (plan->rate[i] + smooth_band + 1e-4f)) {
          donors[donor_cnt].idx = k;
          donors[donor_cnt].rate = plan->rate[k];
          donor_cnt++;
        }
      }

      if (donor_cnt > 1) {
        qsort(donors, (size_t)donor_cnt, sizeof(mpc_slot_order_t),
              compare_mpc_slot_order_asc);
      }

      for (int32_t d_i = 0; d_i < donor_cnt; d_i++) {
        int32_t k = donors[d_i].idx;
        float min_soc = FLT_MAX;
        for (int32_t m = i + 1; m <= k; m++) {
          if (plan->soc_wh[m] < min_soc) {
            min_soc = plan->soc_wh[m];
          }
        }
        float room_i = plan->dis_cap_wh[i] - plan->dis_wh[i];
        float shift = fminf(room_i, fminf(plan->dis_wh[k], min_soc));
        if (shift > 0.5f) {
          plan->dis_wh[i] += shift;
          plan->dis_wh[k] -= shift;
          mpc_sim_soc(n, init_e, max_cap_wh, plan->surplus_wh, plan->chg_wh,
                      plan->dis_wh, plan->soc_wh);
          if ((plan->dis_cap_wh[i] - plan->dis_wh[i]) <= 0.5f) {
            break;
          }
        }
      }
    }
  }

  mpc_sim_soc(n, init_e, max_cap_wh, plan->surplus_wh, plan->chg_wh,
              plan->dis_wh, plan->soc_wh);
}

/* ========================================================================== *
 * Real-Time 15-Minute Demand Guard & Public Schedule Dispatch                *
 * ========================================================================== */

/**
 * @brief Enforces a 15-minute average grid import cap (e.g. 9000 W) at any
 *        time of day and compensates shaved battery capacity during low-load
 *        periods.
 *
 * @param dg              Persisted 15-minute rolling-bucket guard state.
 * @param tel             Live telemetry snapshot.
 * @param cfg             System configuration (`max_demand_15m_w`).
 * @param max_cap_wh      Usable battery capacity above `min_soc` [Wh].
 * @param max_charge_w    Inverter maximum charging power [W].
 * @param max_discharge_w Inverter maximum discharging power [W].
 * @param disp            In/out active-slot dispatch command to guard.
 * @return Short `mode_reason` tag (`"demand_shave"`, `"demand_shave_empty"`,
 *         or `"demand_comp"`) if overridden, or `NULL` if untouched.
 */
static const char *demand_guard_apply(hems_demand_guard_t *dg,
                                      const hems_telemetry_t *tel,
                                      const hems_config_t *cfg,
                                      float max_cap_wh, int32_t max_charge_w,
                                      int32_t max_discharge_w,
                                      hems_dispatch_t *disp) {
  if (!dg || !tel || !cfg || !disp || cfg->max_demand_15m_w <= 0) {
    return NULL;
  }

  const float limit_w = (float)cfg->max_demand_15m_w;
  const time_t now = tel->now_epoch;
  const time_t bucket_start = now - (now % 900);

  /* 1. Reset accumulator on new 15-minute wall-clock bucket */
  if (dg->bucket_start_epoch != bucket_start) {
    dg->bucket_start_epoch = bucket_start;
    dg->grid_import_ws = 0.0;
    dg->shave_active = false;
    dg->last_sample_epoch = bucket_start;
  }

  /* 2. Integrate measured grid import since last tick (clamped for downtime) */
  double dt = (dg->last_sample_epoch > 0 && now > dg->last_sample_epoch)
                  ? (double)(now - dg->last_sample_epoch)
                  : 60.0;
  if (dt > 180.0) {
    dt = 60.0;
  }
  dg->last_sample_epoch = now;

  float live_grid_imp_w = fmaxf(0.0f, tel->ac_grid_power_w);
  dg->grid_import_ws += (double)live_grid_imp_w * dt;

  /* Track debt repayment if battery is currently charging (PV or grid) */
  if (dg->demand_debt_wh > 0.0f && tel->bat_charge_w > 0.0f) {
    dg->demand_debt_wh -= (tel->bat_charge_w * (float)dt) / 3600.0f;
    if (dg->demand_debt_wh < 0.0f) {
      dg->demand_debt_wh = 0.0f;
    }
  }

  /* Remaining seconds in current 15-min bucket (floor at 60s to avoid div/0) */
  float rem_s = HEMS_DEMAND_BUCKET_S - (float)(now - bucket_start);
  if (rem_s < 60.0f) {
    rem_s = 60.0f;
  }

  /* Estimate non-battery house net import:
   * subtract active battery charge, add back active battery discharge */
  float act_chg_w = (tel->bat_charge_w > 0.0f) ? tel->bat_charge_w : 0.0f;
  float act_dis_w = (tel->bat_discharge_w > 0.0f) ? tel->bat_discharge_w : 0.0f;
  float base_grid_w = fmaxf(0.0f, tel->ac_grid_power_w - act_chg_w + act_dis_w);

  /* Elapsed average in current 15-min bucket for dispatch_log */
  float elapsed_s = (float)(now - bucket_start);
  if (elapsed_s < 1.0f) {
    elapsed_s = (float)dt;
  }
  disp->avg15_grid_w = (float)(dg->grid_import_ws / (double)elapsed_s);
  disp->demand_debt_wh = dg->demand_debt_wh;

  /* Projected 15-min average if battery sits idle for the rest of the bucket */
  float proj_avg_w =
      ((float)dg->grid_import_ws + base_grid_w * rem_s) / HEMS_DEMAND_BUCKET_S;

  /* Allowable average grid import for the remainder of the bucket */
  float target_grid_w =
      ((limit_w - HEMS_DEMAND_SHAVE_MARGIN_W) * HEMS_DEMAND_BUCKET_S -
       (float)dg->grid_import_ws) /
      rem_s;

  /* 3. HIGH-LOAD SHAVE: protect 15-min average at any time of day */
  if (proj_avg_w > (limit_w - HEMS_DEMAND_SHAVE_MARGIN_W) ||
      (dg->shave_active &&
       proj_avg_w > (limit_w - 2.0f * HEMS_DEMAND_SHAVE_MARGIN_W))) {
    dg->shave_active = true;

    /* Always cancel grid charging first */
    if (disp->out_w_rte < 0) {
      disp->out_w_rte = 0;
    }

    float req_dis_w = base_grid_w - fmaxf(0.0f, target_grid_w);
    if (req_dis_w > 0.0f && tel->bat_netto_wh > 0.5f) {
      int16_t dis_cmd = (int16_t)lroundf(req_dis_w);
      clamp_discharge_power(&dis_cmd, max_discharge_w);
      disp->stor_ctl_mod = HEMS_CTL_MODE_OUT;
      disp->out_w_rte = dis_cmd;
      disp->in_w_rte = 0;

      /* Record shaved energy as debt for low-load compensation */
      float actual_shave_w = fminf(req_dis_w, (float)max_discharge_w);
      dg->demand_debt_wh += (actual_shave_w * (float)dt) / 3600.0f;
      return "demand_shave";
    }

    /* No usable battery left: still block charging */
    disp->stor_ctl_mod = HEMS_CTL_MODE_AUTO;
    disp->out_w_rte = 0;
    disp->in_w_rte = 0;
    return "demand_shave_empty";
  }

  dg->shave_active = false;

  /* 4. LOW-LOAD COMPENSATION: refill shaved debt when headroom is ample */
  if (dg->demand_debt_wh > 10.0f && disp->out_w_rte >= 0 &&
      tel->bat_netto_wh < (max_cap_wh * 0.90f)) {
    float safe_ceiling_w =
        ((limit_w - HEMS_DEMAND_COMP_MARGIN_W) * HEMS_DEMAND_BUCKET_S -
         (float)dg->grid_import_ws) /
        rem_s;
    float avail_w = safe_ceiling_w - base_grid_w;

    if (avail_w >= HEMS_DEMAND_MIN_COMP_W) {
      /* Refill smoothly over the remaining bucket (at least 15 min) */
      float debt_w = dg->demand_debt_wh / (rem_s / 3600.0f);
      float empty_wh = fmaxf(0.0f, max_cap_wh * 0.90f - tel->bat_netto_wh);
      float cap_w = empty_wh / (rem_s / 3600.0f);

      float chg_w = fminf(avail_w, fminf(debt_w, cap_w));
      if (chg_w >= HEMS_DEMAND_MIN_COMP_W) {
        int16_t chg_cmd = (int16_t)(-lroundf(chg_w));
        clamp_charge_power(&chg_cmd, max_charge_w);
        disp->stor_ctl_mod = HEMS_CTL_MODE_OUT;
        disp->out_w_rte = chg_cmd;
        disp->in_w_rte = 0;
        return "demand_comp";
      }
    }
  }

  return NULL;
}

/**
 * @brief Computes optimal SunSpec battery dispatch commands across the active
 *        rolling horizon.
 *
 * Pipeline stages:
 *  1. Assemble the contiguous epoch-indexed horizon (`mpc_plan_t`) starting at
 *     the aligned current hour, blending live PV (70%) with Solcast forecast
 *     (30%) on slot 0 and crossing midnight seamlessly.
 *  2. Solve the entire horizon once via `mpc_solve_horizon()` so live
 *     single-step ticks (`full_horizon == false`) and full schedule rebuilds
 *     (`full_horizon == true`) produce identical slot-0 decisions.
 *  3. Translate planned charge/discharge/hold actions into SunSpec
 *     `StorCtl_Mod`/`OutWRte`/`InWRte` commands and apply optional community
 *     export, negative-rate forced charging, real-time `max_grid` hysteresis,
 *     heat-pump DHW control, and 15-minute `demand_guard_apply()` overrides.
 *
 * @param state        In/out HEMS state (`ring`, `peaks`, `schedule`, guards).
 * @param telemetry    Current live plant telemetry snapshot.
 * @param cfg          System configuration parameters.
 * @param full_horizon If `true`, populate all solved horizon slots in
 *                     `state->schedule[]`; if `false`, update only slot 0.
 * @param comm_cb      Optional energy-community export callback (may be NULL).
 * @param comm_ctx     Opaque user context forwarded to `comm_cb`.
 * @return `0` on success, `-1` on invalid arguments.
 */
int optimizer_compute_schedule(hems_state_t *state,
                               const hems_telemetry_t *telemetry,
                               const hems_config_t *cfg, bool full_horizon,
                               hems_community_cb_t comm_cb, void *comm_ctx) {
  if (!state || !telemetry || !cfg) {
    return -1;
  }

  time_t base_epoch = hems_align_hour(telemetry->now_epoch);
  int32_t max_discharge = (cfg->m_dcharge_p * cfg->m_dcharge_rate_w) / 100;
  int32_t max_charge = (cfg->m_charge_p * cfg->m_charge_rate_w) / 100;
  int32_t horizon_limit =
      (cfg->lookahead_hours > 0 && cfg->lookahead_hours <= HEMS_BUFFER_SIZE)
          ? cfg->lookahead_hours
          : HEMS_LOOKAHEAD_HOURS;

  float max_cap_wh = 10000.0f;
  if (cfg->t_wh_bat > 0) {
    int32_t min_soc =
        (cfg->min_soc >= 0 && cfg->min_soc < 100) ? cfg->min_soc : 0;
    max_cap_wh = (float)cfg->t_wh_bat * (float)(100 - min_soc) / 100.0f;
  } else if (telemetry->bat_soc_pct > (float)(cfg->min_soc + 1)) {
    float usable_soc_frac =
        (telemetry->bat_soc_pct - (float)cfg->min_soc) / 100.0f;
    max_cap_wh = telemetry->bat_netto_wh / usable_soc_frac;
  }

  if (telemetry->bat_netto_wh > max_cap_wh) {
    max_cap_wh = telemetry->bat_netto_wh;
  }

  float weight_ratio = (float)cfg->forecast_weight / 100.0f;
  float round_trip_eff =
      (cfg->round_trip_eff >= 0.50f && cfg->round_trip_eff <= 1.0f)
          ? cfg->round_trip_eff
          : HEMS_ROUND_TRIP_EFF;
  float battery_wear = (cfg->battery_wear_eur_mwh >= 0.0f)
                           ? cfg->battery_wear_eur_mwh
                           : HEMS_BATTERY_WEAR_EUR_MWH;
  float cheap_band = (cfg->cheap_band_eur_mwh >= 0.0f)
                         ? cfg->cheap_band_eur_mwh
                         : HEMS_CHEAP_BAND_EUR_MWH;
  float hold_spread = (cfg->hold_spread_eur_mwh >= 0.0f)
                          ? cfg->hold_spread_eur_mwh
                          : HEMS_HOLD_SPREAD_EUR_MWH;
  bool is_single_step = !full_horizon;
  int32_t minute = telemetry->local_minute;
  int32_t eff_interval_min = (cfg->interval_min > 0 && cfg->interval_min <= 60)
                                 ? cfg->interval_min
                                 : 60;

  /* 1. Build contiguous rolling epoch horizon (crosses midnight seamlessly) */
  mpc_plan_t plan;
  memset(&plan, 0, sizeof(plan));

  float slot0_rem_hour_frac = 1.0f;
  float slot0_step_hours = 1.0f;
  uint16_t slot0_rvrt_tms = 3600;
  compute_slot_timing(minute, cfg->interval_min, true, &slot0_rem_hour_frac,
                      &slot0_step_hours, &slot0_rvrt_tms);

  for (int32_t off = 0; off < horizon_limit; off++) {
    time_t cur_epoch = base_epoch + ((time_t)off * 3600);
    size_t slot_idx = hems_epoch_to_slot(cur_epoch);
    const hems_slot_t *rd = &state->ring[slot_idx];

    if (!rd->valid || rd->epoch_hour != cur_epoch) {
      break;
    }

    float prod_w = rd->produce * weight_ratio;
    if (off == 0) {
      /* Blend live PV telemetry (70%) with Solcast hourly forecast (30%) */
      float live_pv_w = fmaxf(0.0f, telemetry->pv_power_w);
      prod_w = 0.7f * live_pv_w + 0.3f * prod_w;
    }

    plan.hours[off] = (off == 0) ? slot0_rem_hour_frac : 1.0f;
    plan.rate[off] = rd->rate;
    plan.pv_w[off] = prod_w;
    plan.cons_w[off] = rd->consume;
    plan.count++;
  }

  if (plan.count == 0) {
    return 0;
  }

  /* 2. Solve the entire horizon once (slot 0 is identical for live & rebuild)
   */
  mpc_solve_horizon(&plan, telemetry->bat_netto_wh, max_cap_wh,
                    (float)max_charge, (float)max_discharge, round_trip_eff,
                    battery_wear, cheap_band, hold_spread);

  /* 3. Translate optimal plan into SunSpec commands + real-time safety guards
   */
  int32_t out_limit = is_single_step ? 1 : plan.count;

  for (int32_t off = 0; off < out_limit; off++) {
    time_t cur_epoch = base_epoch + ((time_t)off * 3600);
    size_t slot_idx = hems_epoch_to_slot(cur_epoch);
    const hems_slot_t *rd = &state->ring[slot_idx];

    float prev_cmd_w = 0.0f;
    if (off == 0 && state->schedule[slot_idx].epoch_hour == cur_epoch &&
        state->schedule[slot_idx].out_w_rte < 0) {
      prev_cmd_w = (float)(-state->schedule[slot_idx].out_w_rte);
    }

    float rem_hour_frac = plan.hours[off];
    float step_hours = (off == 0) ? slot0_step_hours : 1.0f;
    uint16_t rvrt_tms = (off == 0) ? slot0_rvrt_tms : 3600;
    float ac_cons =
        (off == 0) ? (telemetry->ac_grid_power_w * step_hours) : 0.0f;

    hems_peak_period_t pd;
    bool has_next_peak = find_active_or_next_peak(state, off, &pd);

    float rem_cons = 0.0f;
    float rem_prod = 0.0f;
    if (has_next_peak) {
      sum_window_metrics(state, base_epoch, off + 1, pd.end_offset,
                         weight_ratio, false, &rem_cons, &rem_prod, NULL, NULL,
                         NULL);
      rem_cons += (rd->consume * rem_hour_frac);
      rem_prod += (plan.pv_w[off] * rem_hour_frac);
    } else {
      rem_cons = rd->consume * rem_hour_frac;
      rem_prod = plan.pv_w[off] * rem_hour_frac;
      pd.sum_consume = rem_cons;
    }

    float bat_netto = plan.soc_wh[off];
    float bat_percent =
        (max_cap_wh > 0.0f) ? (bat_netto / max_cap_wh * 100.0f) : 0.0f;
    if (bat_percent > 100.0f) {
      bat_percent = 100.0f;
    }

    float cur_demand = 0.0f;
    for (int32_t k = off; k < plan.count; k++) {
      cur_demand -= plan.deficit_wh[k];
    }

    float avg_peak_rate = 0.0f;
    bool has_profit_cap =
        has_next_peak &&
        (avg_rate_in_range(state, base_epoch, pd.start_offset, pd.end_offset,
                           false, &avg_peak_rate) == 0);

    hems_dispatch_t disp;
    memset(&disp, 0, sizeof(disp));
    disp.epoch_hour = cur_epoch;
    disp.local_hour = rd->local_hour;
    disp.rate = rd->rate;
    disp.stor_ctl_mod = HEMS_CTL_MODE_AUTO;
    disp.out_w_rte = 0;
    disp.in_w_rte = 0;
    disp.rvrt_tms = rvrt_tms;
    disp.is_peak = pd.is_peak;
    disp.dhw_update_req = false;
    disp.dhw_new_setpoint_c = telemetry->dhw_setpoint_temp_c;
    strncpy(disp.mode_reason, "auto", sizeof(disp.mode_reason) - 1);
    disp.pred_pv_w = plan.pv_w[off];
    disp.pred_cons_w = rd->consume;
    disp.avg_peak_rate = avg_peak_rate;
    disp.max_profitable_rate =
        has_profit_cap ? ((avg_peak_rate - battery_wear) * round_trip_eff)
                       : 0.0f;
    disp.saved_wh = resolve_saved_energy(
        is_single_step, off, rd->local_hour, (off == 0) ? minute : 0, cur_epoch,
        (double)telemetry->bat_netto_wh, state);

    /* Core MPC dispatch mapping */
    if (plan.chg_wh[off] > 0.5f) {
      float chg_w = plan.chg_wh[off] / fmaxf(rem_hour_frac, 1.0f / 60.0f);
      disp.out_w_rte = (int16_t)(-lroundf(chg_w));
      clamp_charge_power(&disp.out_w_rte, max_charge);
      disp.stor_ctl_mod = HEMS_CTL_MODE_OUT;
      strncpy(disp.mode_reason, "valley_charge", sizeof(disp.mode_reason) - 1);
    } else if (plan.dis_wh[off] > 0.5f) {
      float target_w = 0.0f;
      bool is_partial = (plan.dis_wh[off] < (plan.dis_cap_wh[off] - 1.0f));

      if (cfg->strict_discharging || is_partial) {
        target_w = plan.dis_wh[off] / fmaxf(rem_hour_frac, 1.0f / 60.0f);
      } else {
        /* Flex mode: grant discharge headroom for real-time load spikes while
         * reserving energy needed by strictly pricier future slots. */
        float reserved_wh = 0.0f;
        for (int32_t k = off + 1; k < plan.count; k++) {
          if (plan.chg_wh[k] > 0.5f || plan.soc_wh[k] <= 0.5f) {
            break;
          }
          if (plan.dis_wh[k] > 0.5f &&
              plan.rate[k] > (plan.rate[off] + cheap_band)) {
            reserved_wh += plan.dis_wh[k];
          }
        }
        float headroom_wh = fmaxf(plan.dis_wh[off], bat_netto - reserved_wh);
        target_w = headroom_wh / fmaxf(rem_hour_frac, 1.0f / 60.0f);
      }

      disp.out_w_rte = (int16_t)lroundf(target_w);
      clamp_discharge_power(&disp.out_w_rte, max_discharge);
      disp.stor_ctl_mod = HEMS_CTL_MODE_OUT;
      strncpy(disp.mode_reason,
              cfg->strict_discharging ? "peak_merit_strict" : "peak_merit_flex",
              sizeof(disp.mode_reason) - 1);
    } else if (plan.deficit_wh[off] > 0.5f && bat_netto > 0.5f) {
      /* Hold SoC: battery has usable energy that the MPC reserved for a higher-
       * value future slot or terminal reserve. */
      disp.out_w_rte = 0;
      disp.stor_ctl_mod = HEMS_CTL_MODE_OUT;
      strncpy(disp.mode_reason, pd.is_peak ? "peak_hold_soc" : "hold_soc",
              sizeof(disp.mode_reason) - 1);
    }

    /* Optional Grid / Energy Community Export on high SoC */
    if ((cfg->enable_export || cfg->auto_export) && is_single_step &&
        disp.out_w_rte >= 0 && (bat_netto + rem_cons) > 0.0f &&
        disp.saved_wh > 0.0 && pd.sum_consume < 0.0f) {
      int32_t bat_cur = (int32_t)lroundf(bat_netto);
      int32_t bat_feedin =
          (int32_t)lroundf(0.5f * (bat_netto + rem_cons - ac_cons));
      if (bat_feedin > bat_cur) {
        bat_feedin = bat_cur - 1;
      }

      int32_t tmp_in_w_rte = 0;
      if (comm_cb && comm_cb(max_discharge, bat_cur, bat_feedin,
                             eff_interval_min, &tmp_in_w_rte, comm_ctx) == 0) {
        /* Community allocation succeeded */
      } else if (cfg->enable_export) {
        tmp_in_w_rte = (int32_t)lroundf((rd->sell * (float)bat_feedin) / 2.0f);
      }

      if (tmp_in_w_rte > 0 && telemetry->pv_power_w < (float)tmp_in_w_rte) {
        disp.out_w_rte =
            (int16_t)(tmp_in_w_rte +
                      (int32_t)lroundf((-rd->consume / -pd.sum_consume) *
                                       (float)disp.saved_wh));
        clamp_discharge_power(&disp.out_w_rte, max_discharge);
        disp.in_w_rte = (int16_t)(-tmp_in_w_rte);
        disp.stor_ctl_mod = HEMS_CTL_MODE_BOTH;
      }
    }

    /* Negative / Ultra-Low Rate Forced Charging Override */
    if (!pd.is_peak && rd->rate < cfg->min_rate && disp.out_w_rte == 0 &&
        bat_percent < 75.0f) {
      float scale = 1.0f;
      if (rd->rate < 0.0f && state->window_min_rate < -1e-6f) {
        scale = rd->rate / state->window_min_rate;
      } else if (rd->buy > 1.0f) {
        scale = rd->buy / 2.0f;
      }
      float charge_w = (float)cfg->forced_charging * scale;
      if (charge_w > 0.0f) {
        disp.out_w_rte = (int16_t)(-lroundf(charge_w));
        clamp_charge_power(&disp.out_w_rte, max_charge);
        disp.stor_ctl_mod = HEMS_CTL_MODE_OUT;
        strncpy(disp.mode_reason, "forced_charge",
                sizeof(disp.mode_reason) - 1);
      }
    }

    /* Real-Time Max-Grid Import & Oscillation Guard (off == 0 only) */
    if (off == 0) {
      bool charging_requested = (disp.out_w_rte < 0);

      if (charging_requested && cfg->max_grid > 0) {
        float max_grid_w = (float)cfg->max_grid;
        float margin_w = fminf(HEMS_GRID_MARGIN_W, max_grid_w * 0.10f);
        float hyst_w = fminf(HEMS_GRID_HYST_W, max_grid_w * 0.25f);
        float min_charge_w =
            fminf(HEMS_GRID_MIN_CHARGE_W, (hyst_w - margin_w) * 0.8f);
        if (min_charge_w < 0.0f) {
          min_charge_w = 0.0f;
        }

        float active_charge_w =
            (telemetry->bat_charge_w > 0.0f) ? telemetry->bat_charge_w : 0.0f;
        float base_grid_w = telemetry->ac_grid_power_w - active_charge_w;
        float release_threshold_w = max_grid_w - hyst_w;
        float target_ceiling_w = max_grid_w - margin_w;
        float req_charge_w = (float)(-disp.out_w_rte);

        if (state->grid_hold_active &&
            state->grid_hold_until_epoch >
                (telemetry->now_epoch + (time_t)HEMS_GRID_HOLD_COOLDOWN_S)) {
          state->grid_hold_until_epoch =
              telemetry->now_epoch + (time_t)HEMS_GRID_HOLD_COOLDOWN_S;
        }

        if (telemetry->ac_grid_power_w > max_grid_w) {
          state->grid_hold_active = true;
          state->grid_hold_until_epoch =
              telemetry->now_epoch + (time_t)HEMS_GRID_HOLD_COOLDOWN_S;
        } else if (state->grid_hold_active) {
          if (telemetry->now_epoch >= state->grid_hold_until_epoch &&
              base_grid_w <= release_threshold_w) {
            state->grid_hold_active = false;
            state->grid_hold_until_epoch = 0;
          }
        }

        if (state->grid_hold_active) {
          disp.stor_ctl_mod = HEMS_CTL_MODE_OUT;
          disp.out_w_rte = 0;
          disp.in_w_rte = 0;
          strncpy(disp.mode_reason, "grid_guard_hold",
                  sizeof(disp.mode_reason) - 1);
        } else {
          float avail_w = target_ceiling_w - base_grid_w;
          float target_charge_w = fminf(req_charge_w, avail_w);

          if (avail_w < min_charge_w) {
            state->grid_hold_active = true;
            state->grid_hold_until_epoch =
                telemetry->now_epoch + (time_t)HEMS_GRID_HOLD_COOLDOWN_S;
            disp.stor_ctl_mod = HEMS_CTL_MODE_OUT;
            disp.out_w_rte = 0;
            disp.in_w_rte = 0;
            strncpy(disp.mode_reason, "grid_guard_hold",
                    sizeof(disp.mode_reason) - 1);
          } else {
            if (active_charge_w > 0.0f && prev_cmd_w > 0.0f &&
                fabsf(target_charge_w - prev_cmd_w) < HEMS_GRID_DEADBAND_W &&
                prev_cmd_w <= req_charge_w && prev_cmd_w <= (float)max_charge &&
                (base_grid_w + prev_cmd_w) <= max_grid_w) {
              target_charge_w = prev_cmd_w;
            }

            disp.out_w_rte = (int16_t)(-lroundf(target_charge_w));
            clamp_charge_power(&disp.out_w_rte, max_charge);
            disp.stor_ctl_mod = HEMS_CTL_MODE_OUT;
            disp.in_w_rte = 0;
          }
        }
      } else {
        state->grid_hold_active = false;
        state->grid_hold_until_epoch = 0;

        if (!pd.is_peak &&
            telemetry->ac_grid_power_w > (1.5f * -(float)cfg->max_energy)) {
          disp.out_w_rte = 0;
          disp.in_w_rte = 0;
          disp.stor_ctl_mod = HEMS_CTL_MODE_AUTO;
        }
      }
    }

    /* Heat-Pump DHW Control */
    if (cfg->enable_heatpump && is_single_step) {
      if (pd.is_peak) {
        if (telemetry->dhw_setpoint_temp_c > 40.0f) {
          disp.dhw_update_req = true;
          disp.dhw_new_setpoint_c = 40.0f;
        }
      } else if (has_next_peak && (pd.start_offset - off) > 0 &&
                 telemetry->dhw_setpoint_temp_c > -100.0f) {
        if ((telemetry->dhw_actual_temp_c < 5.0f ||
             telemetry->dhw_actual_temp_c > 85.0f) &&
            telemetry->dhw_setpoint_temp_c > 40.0f) {
          disp.dhw_update_req = true;
          disp.dhw_new_setpoint_c = 40.0f;
        } else if (telemetry->dhw_actual_temp_c > 35.0f &&
                   telemetry->dhw_actual_temp_c <= 38.0f &&
                   fabsf(telemetry->dhw_setpoint_temp_c - 40.0f) < 0.05f) {
          disp.dhw_update_req = true;
          disp.dhw_new_setpoint_c =
              roundf((telemetry->dhw_actual_temp_c + 5.5f) * 10.0f) / 10.0f;
        } else if (telemetry->dhw_actual_temp_c >=
                       telemetry->dhw_setpoint_temp_c &&
                   telemetry->dhw_setpoint_temp_c > 40.0f) {
          disp.dhw_update_req = true;
          disp.dhw_new_setpoint_c = 40.0f;
        }
      }
    }

    /* Apply 15-minute average demand guard at any time of day (off == 0) */
    if (off == 0) {
      const char *dg_reason =
          demand_guard_apply(&state->demand_guard, telemetry, cfg, max_cap_wh,
                             max_charge, max_discharge, &disp);
      if (dg_reason) {
        strncpy(disp.mode_reason, dg_reason, sizeof(disp.mode_reason) - 1);
      }
      disp.demand_debt_wh = state->demand_guard.demand_debt_wh;
    }

    disp.mode_reason[sizeof(disp.mode_reason) - 1] = '\0';
    disp.cur_demand_wh = cur_demand;
    state->schedule[slot_idx] = disp;
  }

  return 0;
}