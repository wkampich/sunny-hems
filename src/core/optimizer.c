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
 * @brief Implementation of HEMS predictive math and battery dispatch control.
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
#define HEMS_BATTERY_WEAR_EUR_MWH \
  25.0f /* Degradation / cycle cost in EUR/MWh (25.0 = 2.5 ct/kWh) */
#endif

#ifndef HEMS_CHEAP_BAND_EUR_MWH
#define HEMS_CHEAP_BAND_EUR_MWH \
  5.0f /* Price band (0.5 ct/kWh) for merit-order charging/discharging */
#endif

#ifndef HEMS_HOLD_SPREAD_EUR_MWH
#define HEMS_HOLD_SPREAD_EUR_MWH \
  10.0f /* Min peak-vs-valley spread (1.0 ct/kWh) to hold existing SoC */
#endif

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

/**
 * @brief Candidate slot descriptor used for merit-order (cheapest-first)
 * grid-charging allocation.
 */
typedef struct {
  size_t slot_idx; /**< Ring buffer index (`0..HEMS_BUFFER_SIZE - 1`). */
  size_t
      orig_order; /**< Chronological position for deterministic tie-breaking. */
  float rate; /**< Raw spot price [EUR/MWh] for cross-midnight comparison. */
  float hours; /**< Effective duration [h] (`rem_hour_frac` for slot 0, `1.0f`
                  otherwise). */
} charge_slot_cand_t;

/**
 * @brief `qsort()` comparator ordering `charge_slot_cand_t` by raw spot price
 * ascending, breaking ties chronologically.
 */
static int compare_charge_cands(const void *a, const void *b) {
  const charge_slot_cand_t *ca = (const charge_slot_cand_t *)a;
  const charge_slot_cand_t *cb = (const charge_slot_cand_t *)b;
  if (ca->rate < cb->rate)
    return -1;
  if (ca->rate > cb->rate)
    return 1;
  /* Tie-break: prefer earlier slot */
  if (ca->orig_order < cb->orig_order)
    return -1;
  if (ca->orig_order > cb->orig_order)
    return 1;
  return 0;
}

/**
 * @brief Distributes a total required charge (in Wh) across target off-peak
 * slots using tiered flat-power merit-order allocation.
 *
 * Sorts `charge_slots` by raw spot price (`slot->rate`) ascending so
 * pre-midnight and post-midnight hours are compared directly without per-day
 * normalization bias. Groups slots within `HEMS_CHEAP_BAND_EUR_MWH` of the
 * tier minimum and distributes charge at a flat power across the tier to avoid
 * high grid peak power, spilling to the next tier only if `max_charge_w` is
 * reached.
 *
 * @param state            The active HEMS state containing the ring buffer.
 * @param charge_slots     Array of slot indices (`0..47`) targeted for
 * charging.
 * @param count            Number of valid indices in `charge_slots`.
 * @param total_req_wh     Total energy required to charge (positive Wh).
 * @param max_charge_w     Maximum allowed charging power of the inverter (W).
 * @param first_slot_hours Remaining duration (in hours) of `charge_slots[0]`
 *                         (`rem_hour_frac`).
 */
static void distribute_charge_by_cost(hems_state_t *state,
                                      const size_t charge_slots[], size_t count,
                                      float total_req_wh, float max_charge_w,
                                      float first_slot_hours,
                                      float cheap_band_eur_mwh) {
  if (count == 0 || total_req_wh <= 0.0f || max_charge_w <= 0.0f) {
    return;
  }

  if (first_slot_hours <= 0.05f || first_slot_hours > 1.0f) {
    first_slot_hours = 1.0f;
  }
  if (count > HEMS_BUFFER_SIZE) {
    count = HEMS_BUFFER_SIZE;
  }

  charge_slot_cand_t cands[HEMS_BUFFER_SIZE];
  for (size_t i = 0; i < count; i++) {
    size_t idx = charge_slots[i];
    cands[i].slot_idx = idx;
    cands[i].orig_order = i;
    cands[i].rate = state->ring[idx].rate;
    cands[i].hours = (i == 0) ? first_slot_hours : 1.0f;
  }

  /* Sort strictly by raw spot price (EUR/MWh) ascending across midnight */
  qsort(cands, count, sizeof(charge_slot_cand_t), compare_charge_cands);

  float remaining_wh = total_req_wh;
  size_t i = 0;

  while (i < count) {
    if (remaining_wh <= 0.5f) {
      size_t idx = cands[i].slot_idx;
      hems_dispatch_t *d = &state->schedule[idx];
      d->out_w_rte = 0;
      d->stor_ctl_mod = HEMS_CTL_MODE_AUTO;
      i++;
      continue;
    }

    /* Group consecutive cheap slots within HEMS_CHEAP_BAND_EUR_MWH */
    float tier_max_rate = cands[i].rate + cheap_band_eur_mwh;
    size_t tier_end = i + 1;
    float tier_hours = cands[i].hours;

    while (tier_end < count && cands[tier_end].rate <= tier_max_rate) {
      tier_hours += cands[tier_end].hours;
      tier_end++;
    }

    /* Constant flat power across all slots in this cheap tier */
    float tier_cap_wh = max_charge_w * tier_hours;
    float tier_alloc_wh = fminf(remaining_wh, tier_cap_wh);
    float target_w = (tier_hours > 0.0f) ? (tier_alloc_wh / tier_hours) : 0.0f;
    if (target_w > max_charge_w) {
      target_w = max_charge_w;
    }

    for (size_t k = i; k < tier_end; k++) {
      size_t idx = cands[k].slot_idx;
      hems_dispatch_t *d = &state->schedule[idx];
      d->out_w_rte = (int16_t)(-lroundf(target_w));
      clamp_charge_power(&d->out_w_rte, (int32_t)max_charge_w);
      d->stor_ctl_mod = HEMS_CTL_MODE_OUT;
    }

    remaining_wh -= tier_alloc_wh;
    i = tier_end;
  }
}

/**
 * @brief Candidate slot descriptor used for merit-order (most-expensive-first)
 * peak discharging allocation.
 */
typedef struct {
  size_t orig_order; /**< Chronological offset from active slot (`0` = current). */
  float rate;        /**< Raw spot price [EUR/MWh] for descending ranking. */
  float deficit_w;   /**< Predicted net household deficit capped to max_discharge [W]. */
  float hours;       /**< Effective slot duration [h] (`rem_hour_frac` for slot 0). */
  float need_wh;     /**< Predicted net deficit energy `deficit_w * hours` [Wh]. */
} discharge_slot_cand_t;

/**
 * @brief `qsort()` comparator ordering `discharge_slot_cand_t` by raw spot
 * price descending, breaking ties chronologically.
 */
static int compare_discharge_cands(const void *a, const void *b) {
  const discharge_slot_cand_t *da = (const discharge_slot_cand_t *)a;
  const discharge_slot_cand_t *db = (const discharge_slot_cand_t *)b;
  if (da->rate > db->rate)
    return -1;
  if (da->rate < db->rate)
    return 1;
  /* Tie-break: prefer earlier slot */
  if (da->orig_order < db->orig_order)
    return -1;
  if (da->orig_order > db->orig_order)
    return 1;
  return 0;
}

/**
 * @brief Computes merit-order peak discharge power for the active slot
 * (`orig_order == 0`) across remaining peak slots.
 *
 * Sorts `cands` descending by spot price and groups tiers within
 * `band_eur_mwh`, budgeting against each slot's predicted household deficit so
 * energy is not stranded in low-load hours:
 *  - Unfunded shoulder tiers (`remaining_wh <= 0.5f`): returns Hold-SoC (`0 W`,
 *    `HEMS_CTL_MODE_OUT`).
 *  - Marginal tier (`0 < remaining_wh < tier_need_wh`): scales proportionally
 *    (`deficit_w * remaining_wh / tier_need_wh`).
 *  - Fully funded tiers (`remaining_wh >= tier_need_wh`):
 *      * `strict == true`: caps strictly to predicted household deficit.
 *      * `strict == false`: allows live battery capacity headroom while
 *        reserving predicted need of all strictly pricier future peak slots.
 *
 * @return true to apply `HEMS_CTL_MODE_OUT` with `*out_w_rte`, false for AUTO.
 */
static bool distribute_discharge_by_cost(discharge_slot_cand_t cands[],
                                         size_t count, float avail_bat_wh,
                                         float max_discharge_w,
                                         float band_eur_mwh, bool strict,
                                         int16_t *out_w_rte) {
  *out_w_rte = 0;
  if (count == 0 || avail_bat_wh <= 0.5f || max_discharge_w <= 0.0f) {
    return false;
  }

  qsort(cands, count, sizeof(discharge_slot_cand_t), compare_discharge_cands);

  float remaining_wh = avail_bat_wh;
  size_t i = 0;

  while (i < count) {
    float tier_min_rate = cands[i].rate - band_eur_mwh;
    size_t tier_end = i + 1;
    float tier_need_wh = cands[i].need_wh;
    bool has_cur = (cands[i].orig_order == 0);
    size_t cur_pos = i;

    while (tier_end < count && cands[tier_end].rate >= tier_min_rate) {
      tier_need_wh += cands[tier_end].need_wh;
      if (cands[tier_end].orig_order == 0) {
        has_cur = true;
        cur_pos = tier_end;
      }
      tier_end++;
    }

    if (has_cur) {
      if (remaining_wh <= 0.5f) {
        /* Unfunded cheaper peak shoulder: Hold SoC for pricier hours */
        *out_w_rte = 0;
        return true;
      }

      float target_w = 0.0f;
      if (remaining_wh >= tier_need_wh) {
        if (strict) {
          target_w = cands[cur_pos].deficit_w;
        } else {
          float headroom_wh = remaining_wh;
          for (size_t k = i; k < tier_end; k++) {
            if (cands[k].orig_order > 0 &&
                cands[k].rate > cands[cur_pos].rate) {
              headroom_wh -= cands[k].need_wh;
            }
          }
          if (headroom_wh < cands[cur_pos].need_wh) {
            headroom_wh = cands[cur_pos].need_wh;
          }
          target_w = headroom_wh / cands[cur_pos].hours;
        }
      } else if (tier_need_wh > 0.0f) {
        float ratio = remaining_wh / tier_need_wh;
        target_w = cands[cur_pos].deficit_w * ratio;
      }

      if (target_w < 0.0f) {
        target_w = 0.0f;
      }
      *out_w_rte = (int16_t)lroundf(target_w);
      clamp_discharge_power(out_w_rte, (int32_t)max_discharge_w);
      return true;
    }

    if (remaining_wh > 0.0f) {
      remaining_wh -= tier_need_wh;
      if (remaining_wh < 0.0f) {
        remaining_wh = 0.0f;
      }
    }
    i = tier_end;
  }

  return false;
}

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

  /* Prefer configured nominal battery capacity and min_soc if available;
   * otherwise derive usable capacity safely from telemetry. */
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

  float sim_bat_netto = telemetry->bat_netto_wh;
  float weight_ratio = (float)cfg->forecast_weight / 100.0f;
  float round_trip_eff = (cfg->round_trip_eff >= 0.50f &&
                          cfg->round_trip_eff <= 1.0f)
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

  /* Interval minutes passed to external community callback (defaults to 60 if
   * 0) */
  int32_t eff_interval_min = (cfg->interval_min > 0 && cfg->interval_min <= 60)
                                 ? cfg->interval_min
                                 : 60;

  for (int32_t off = 0; off < horizon_limit; off++) {
    time_t cur_epoch = base_epoch + ((time_t)off * 3600);
    size_t slot_idx = hems_epoch_to_slot(cur_epoch);
    const hems_slot_t *rd = &state->ring[slot_idx];

    if (!rd->valid || rd->epoch_hour != cur_epoch) {
      break;
    }

    /* Capture previous tick's commanded charge power before
     * distribute_charge_by_cost() overwrites state->schedule[slot_idx]. */
    float prev_cmd_w = 0.0f;
    if (off == 0 && state->schedule[slot_idx].epoch_hour == cur_epoch &&
        state->schedule[slot_idx].out_w_rte < 0) {
      prev_cmd_w = (float)(-state->schedule[slot_idx].out_w_rte);
    }

    float rem_hour_frac = 1.0f;
    float step_hours = 1.0f;
    uint16_t rvrt_tms = 3600;
    compute_slot_timing(minute, cfg->interval_min, (off == 0), &rem_hour_frac,
                        &step_hours, &rvrt_tms);

    /* Scale instantaneous grid power across the active evaluation step (not
     * full hour if running on short sub-hour ticks) to avoid extrapolating
     * short load spikes. */
    float ac_cons =
        (off == 0) ? (telemetry->ac_grid_power_w * step_hours) : 0.0f;
    float slot_weighted_prod = rd->produce * weight_ratio;
    if (off == 0) {
      /* Blend live PV telemetry (70%) with the hourly Solcast forecast (30%)
       * so sudden cloud cover is reflected immediately. */
      float live_pv_w = fmaxf(0.0f, telemetry->pv_power_w);
      slot_weighted_prod = 0.7f * live_pv_w + 0.3f * slot_weighted_prod;
    }

    hems_peak_period_t pd;
    bool has_next_peak = find_active_or_next_peak(state, off, &pd);

    float rem_cons = 0.0f;
    float rem_prod = 0.0f;

    if (!has_next_peak) {
      pd.sum_consume = rd->consume * rem_hour_frac;
      pd.sum_produce = slot_weighted_prod * rem_hour_frac;
      pd.sum_diff = pd.sum_consume + pd.sum_produce;
    } else {
      /* Sum remaining whole hours after `off` up to `pd.end_offset`: `[off + 1,
       * pd.end_offset)` */
      int32_t query_off = off;
      if (cfg->compat_legacy_bounds && rd->local_hour == 23 && query_off > 0) {
        query_off = off - 1;
      }

      sum_window_metrics(state, base_epoch, query_off + 1, pd.end_offset,
                         weight_ratio, false, &rem_cons, &rem_prod, NULL, NULL,
                         NULL);

      rem_cons += (rd->consume * rem_hour_frac);
      rem_prod += (slot_weighted_prod * rem_hour_frac);

      /* Compute expected production and buy weights strictly inside the
       * off-peak valley `[off, pd.start_offset)` before the upcoming peak
       * starts. */
      if (off < pd.start_offset) {
        float valley_cons = 0.0f;
        float valley_prod = 0.0f;
        float valley_buy = 0.0f;
        sum_window_metrics(state, base_epoch, off + 1, pd.start_offset,
                           weight_ratio, false, &valley_cons, &valley_prod,
                           &valley_buy, NULL, NULL);
        pd.sum_produce = valley_prod + (slot_weighted_prod * rem_hour_frac);
        pd.sum_buy = valley_buy + rd->buy;
      }
      pd.sum_diff = pd.sum_consume + pd.sum_produce;
    }

    float shifted_load_wh = 0.0f;
    float sim_target_peak_rate = 0.0f;
    bool has_sim_peak_rate = false;

    /* Off-peak multi-valley simulation (port of ctrl_simulation) */
    if (!pd.is_peak && cfg->enable_simulation) {
      (void)simulate_load_shift_internal(state, base_epoch, off, &pd,
                                         &shifted_load_wh,
                                         &sim_target_peak_rate,
                                         &has_sim_peak_rate);
    }

    /* Initialize default dispatch record for this slot */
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

    double bat_saved =
        resolve_saved_energy(is_single_step, off, rd->local_hour, minute,
                             cur_epoch, (double)telemetry->bat_netto_wh, state);
    disp.saved_wh = bat_saved;

    float bat_netto = sim_bat_netto;
    float bat_percent =
        (max_cap_wh > 0.0f) ? (sim_bat_netto / max_cap_wh * 100.0f) : 0.0f;
    float cur_demand = 0.0f;

    if (bat_percent > 100.0f)
      bat_percent = 100.0f;

    if (pd.is_peak) {
      /* ==================== PEAK PERIOD DISPATCH ==================== */
      cur_demand = HEMS_DEMAND_OVERHEAD * (rem_prod + rem_cons - ac_cons);
      if (cur_demand > 0.0f) {
        cur_demand = 0.0f;
      }

      if (bat_netto <= 0.0f || (bat_netto + cur_demand) > 0.0f) {
        disp.out_w_rte = 0;
        disp.stor_ctl_mod = HEMS_CTL_MODE_AUTO;
      } else {
        discharge_slot_cand_t d_cands[HEMS_BUFFER_SIZE];
        size_t d_count = 0;

        for (int32_t p_off = off;
             p_off < pd.end_offset && d_count < HEMS_BUFFER_SIZE; p_off++) {
          const hems_slot_t *ps = get_slot_at_offset(state, base_epoch, p_off);
          if (!ps) {
            continue;
          }
          float prod_p = (p_off == off) ? slot_weighted_prod
                                        : (ps->produce * weight_ratio);
          float net_p = ps->consume + prod_p;
          float def_w = (net_p < 0.0f) ? (-net_p) : 0.0f;
          if (def_w > (float)max_discharge) {
            def_w = (float)max_discharge;
          }
          float hrs_p = (p_off == off) ? rem_hour_frac : 1.0f;
          if (hrs_p < (1.0f / 60.0f)) {
            hrs_p = 1.0f / 60.0f;
          } else if (hrs_p > 1.0f) {
            hrs_p = 1.0f;
          }

          d_cands[d_count].orig_order = (size_t)(p_off - off);
          d_cands[d_count].rate = ps->rate;
          d_cands[d_count].deficit_w = def_w;
          d_cands[d_count].hours = hrs_p;
          d_cands[d_count].need_wh = def_w * hrs_p;
          d_count++;
        }

        int16_t target_out_w = 0;
        if (distribute_discharge_by_cost(d_cands, d_count, bat_netto,
                                         (float)max_discharge, cheap_band,
                                         cfg->strict_discharging,
                                         &target_out_w)) {
          disp.out_w_rte = target_out_w;
          disp.stor_ctl_mod = HEMS_CTL_MODE_OUT;
        } else {
          disp.out_w_rte = 0;
          disp.stor_ctl_mod = HEMS_CTL_MODE_AUTO;
        }
      }

      /* Optional Grid / Energy Community Export on high SoC */
      if ((cfg->enable_export || cfg->auto_export) && is_single_step &&
          (bat_netto + rem_cons) > 0.0f && bat_saved > 0.0) {
        int32_t bat_cur = (int32_t)lroundf(bat_netto);
        int32_t bat_feedin =
            (int32_t)lroundf(0.5f * (bat_netto + rem_cons - ac_cons));
        if (bat_feedin > bat_cur) {
          bat_feedin = bat_cur - 1;
        }

        int32_t tmp_in_w_rte = 0;
        if (comm_cb &&
            comm_cb(max_discharge, bat_cur, bat_feedin, eff_interval_min,
                    &tmp_in_w_rte, comm_ctx) == 0) {
          /* Community allocation succeeded */
        } else if (cfg->enable_export) {
          tmp_in_w_rte =
              (int32_t)lroundf((rd->sell * (float)bat_feedin) / 2.0f);
        }

        if (tmp_in_w_rte > 0 && telemetry->pv_power_w < (float)tmp_in_w_rte &&
            pd.sum_consume < 0.0f) {
          disp.out_w_rte =
              (int16_t)(tmp_in_w_rte +
                        (int32_t)lroundf((-rd->consume / -pd.sum_consume) *
                                         (float)bat_saved));
          clamp_discharge_power(&disp.out_w_rte, max_discharge);
          disp.in_w_rte = (int16_t)(-tmp_in_w_rte);
          disp.stor_ctl_mod = HEMS_CTL_MODE_BOTH;
        }
      }

      /* Heat-pump DHW peak reset (reset boost back to 40.0 C during peak) */
      if (cfg->enable_heatpump && is_single_step &&
          telemetry->dhw_setpoint_temp_c > 40.0f) {
        disp.dhw_update_req = true;
        disp.dhw_new_setpoint_c = 40.0f;
      }

      /* Clear off-peak max-grid charge guard latch during peak slots */
      if (off == 0) {
        state->grid_hold_active = false;
        state->grid_hold_until_epoch = 0;
      }

    } else {
      /* ================== OFF-PEAK PERIOD DISPATCH ================== */
      /* `rem_prod + rem_cons` already spans `[off, pd.end_offset)` (both valley
       * and peak). Only add simulated extra multi-valley shifted load
       * (`pd.sum_consume - pd.sum_diff_orig`) without double-counting the
       * peak's base consumption or valley solar. */
      float net_window_balance =
          rem_prod + rem_cons + shifted_load_wh - ac_cons;
      cur_demand = HEMS_DEMAND_OVERHEAD * net_window_balance;
      if (cur_demand > 0.0f) {
        cur_demand = 0.0f;
      }

      /* Demand-weighted target peak rate for both the charge profitability
       * gate and off-peak Hold-SoC preservation check. */
      float avg_peak_rate = 0.0f;
      bool has_profit_cap = false;
      if (has_sim_peak_rate) {
        avg_peak_rate = sim_target_peak_rate;
        has_profit_cap = true;
      } else if (has_next_peak &&
                 avg_rate_in_range(state, base_epoch, pd.start_offset,
                                   pd.end_offset, false,
                                   &avg_peak_rate) == 0) {
        has_profit_cap = true;
      }

      /* Preserve existing usable SoC across non-charging off-peak slots when
       * an upcoming peak is meaningfully pricier than the current valley slot. */
      bool hold_soc_beneficial =
          has_next_peak && (off < pd.start_offset) && (bat_netto > 0.5f) &&
          has_profit_cap &&
          (avg_peak_rate > (rd->rate + hold_spread));

      if ((bat_netto + cur_demand) < 0.0f && bat_percent < 90.0f) {
        if (rem_cons < 0.0f && pd.sum_buy > 0.0f) {

          size_t charge_slots[HEMS_BUFFER_SIZE];
          size_t count = 0;
          bool cur_slot_profitable = false;

          int32_t limit_off = (pd.is_peak == false && pd.start_offset > off)
                                  ? pd.start_offset
                                  : (off + 1);

          /* Round-trip efficiency & battery wear gate: compute the maximum
           * valley spot rate that remains profitable against the upcoming
           * peak average rate. */
          float max_profitable_rate =
              (avg_peak_rate - battery_wear) * round_trip_eff;

          for (int32_t c_off = off;
               c_off < limit_off && count < HEMS_BUFFER_SIZE; c_off++) {
            time_t c_epoch = base_epoch + ((time_t)c_off * 3600);
            size_t c_idx = hems_epoch_to_slot(c_epoch);
            if (!state->ring[c_idx].valid ||
                state->ring[c_idx].epoch_hour != c_epoch) {
              continue;
            }
            if (has_profit_cap &&
                state->ring[c_idx].rate >= max_profitable_rate) {
              continue;
            }
            if (c_off == off) {
              cur_slot_profitable = true;
            }
            charge_slots[count++] = c_idx;
          }

          /* Only excess PV after covering valley house load charges the
           * battery */
          float valley_net_surplus = 0.0f;
          for (int32_t v = off; v < limit_off; v++) {
            const hems_slot_t *vs = get_slot_at_offset(state, base_epoch, v);
            if (!vs) {
              continue;
            }
            float frac = (v == off) ? rem_hour_frac : 1.0f;
            float prod_v =
                (v == off) ? slot_weighted_prod : (vs->produce * weight_ratio);
            float net_v = (prod_v + vs->consume) * frac;
            if (net_v > 0.0f) {
              valley_net_surplus += net_v;
            }
          }

          float required_charge_wh =
              (-pd.sum_consume) - valley_net_surplus - bat_netto;
          if (required_charge_wh < 0.0f) {
            required_charge_wh = 0.0f;
          }

          /* Cap to the physical remaining battery capacity */
          float empty_wh = max_cap_wh - bat_netto;
          if (empty_wh < 0.0f)
            empty_wh = 0.0f;
          if (required_charge_wh > empty_wh) {
            required_charge_wh = empty_wh;
          }

          if (required_charge_wh > 0.5f && count > 0) {
            float first_slot_hours = cur_slot_profitable ? rem_hour_frac : 1.0f;
            distribute_charge_by_cost(state, charge_slots, count,
                                      required_charge_wh, (float)max_charge,
                                      first_slot_hours, cheap_band);
          }

          if (required_charge_wh > 0.5f && cur_slot_profitable &&
              state->schedule[slot_idx].out_w_rte < 0) {
            disp.out_w_rte = state->schedule[slot_idx].out_w_rte;
            disp.stor_ctl_mod = state->schedule[slot_idx].stor_ctl_mod;
          } else {
            disp.out_w_rte = 0;
            disp.stor_ctl_mod =
                hold_soc_beneficial ? HEMS_CTL_MODE_OUT : HEMS_CTL_MODE_AUTO;
          }

        } else {
          disp.out_w_rte = 0;
          disp.stor_ctl_mod =
              hold_soc_beneficial ? HEMS_CTL_MODE_OUT : HEMS_CTL_MODE_AUTO;
        }
      } else if ((bat_netto + cur_demand) > 0.0f) {
        disp.out_w_rte = 0;
        disp.stor_ctl_mod = HEMS_CTL_MODE_AUTO;

        if ((cfg->enable_export || cfg->auto_export) && is_single_step &&
            (bat_netto + pd.sum_consume) > 0.0f && pd.sum_consume < 0.0f) {
          int32_t bat_cur = (int32_t)lroundf(bat_netto);
          int32_t bat_feedin =
              (int32_t)lroundf(0.5f * (bat_netto + pd.sum_consume - ac_cons));
          if (bat_feedin > bat_cur) {
            bat_feedin = bat_cur - 1;
          }

          int32_t tmp_in_w_rte = 0;
          if (comm_cb &&
              comm_cb(max_discharge, bat_cur, bat_feedin, eff_interval_min,
                      &tmp_in_w_rte, comm_ctx) == 0) {
            /* Community allocation succeeded */
          } else if (cfg->enable_export) {
            tmp_in_w_rte =
                (int32_t)lroundf((rd->sell * (float)bat_feedin) / 2.0f);
          }

          if (tmp_in_w_rte > 0 && telemetry->pv_power_w < (float)tmp_in_w_rte) {
            disp.out_w_rte =
                (int16_t)(tmp_in_w_rte +
                          (int32_t)lroundf((-rd->consume / -pd.sum_consume) *
                                           (float)bat_saved));
            clamp_discharge_power(&disp.out_w_rte, max_discharge);
            disp.in_w_rte = (int16_t)(-tmp_in_w_rte);
            disp.stor_ctl_mod = HEMS_CTL_MODE_BOTH;
          }
        }
      } else {
        disp.out_w_rte = 0;
        disp.stor_ctl_mod =
            hold_soc_beneficial ? HEMS_CTL_MODE_OUT : HEMS_CTL_MODE_AUTO;
      }

      /* Negative/Ultra-Low Rate Forced Charging Override */
      if (rd->rate < cfg->min_rate && disp.out_w_rte == 0 &&
          bat_percent < 75.0f) {
        float scale = 1.0f;
        if (rd->rate < 0.0f && state->window_min_rate < -1e-6f) {
          /* Both negative: deeper negative price -> larger ratio in (0, 1] */
          scale = rd->rate / state->window_min_rate;
        } else if (rd->buy > 1.0f) {
          /* Low positive price below min_rate: scale proportionally with buy
           * weight */
          scale = rd->buy / 2.0f;
        }
        float charge_w = (float)cfg->forced_charging * scale;
        if (charge_w > 0.0f) {
          disp.out_w_rte = (int16_t)(-lroundf(charge_w));
          clamp_charge_power(&disp.out_w_rte, max_charge);
          disp.stor_ctl_mod = HEMS_CTL_MODE_OUT;
        }
      }

      /* Real-Time Max-Grid Import & Oscillation Guard (off == 0 only).
       * Applies uniformly to both valley grid-charging and forced charging:
       *  - Immediate switch to Hold-SoC (OUT, 0, 0) if ac_grid_power_w >
       * max_grid.
       *  - Subtracts live measured battery charge power to estimate non-battery
       *    grid import and prevent deterministic self-oscillation.
       *  - Enforces a cooldown timer + hysteresis band before resuming
       * charging, plus a deadband to avoid chasing minor load ripple. */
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

          /* Subtract live measured battery charging power from grid import */
          float active_charge_w =
              (telemetry->bat_charge_w > 0.0f) ? telemetry->bat_charge_w : 0.0f;
          float base_grid_w = telemetry->ac_grid_power_w - active_charge_w;
          float release_threshold_w = max_grid_w - hyst_w;
          float target_ceiling_w = max_grid_w - margin_w;
          float req_charge_w = (float)(-disp.out_w_rte);

          /* Guard against backward system clock jumps */
          if (state->grid_hold_active &&
              state->grid_hold_until_epoch >
                  (telemetry->now_epoch + (time_t)HEMS_GRID_HOLD_COOLDOWN_S)) {
            state->grid_hold_until_epoch =
                telemetry->now_epoch + (time_t)HEMS_GRID_HOLD_COOLDOWN_S;
          }

          /* 1. Hard trip: measured grid import strictly exceeds max_grid */
          if (telemetry->ac_grid_power_w > max_grid_w) {
            state->grid_hold_active = true;
            state->grid_hold_until_epoch =
                telemetry->now_epoch + (time_t)HEMS_GRID_HOLD_COOLDOWN_S;
          }
          /* 2. Release check while latched in Hold-SoC */
          else if (state->grid_hold_active) {
            if (telemetry->now_epoch >= state->grid_hold_until_epoch &&
                base_grid_w <= release_threshold_w) {
              state->grid_hold_active = false;
              state->grid_hold_until_epoch = 0;
            }
          }

          if (state->grid_hold_active) {
            /* Hold SoC: StorCtl_Mod=OUT(2), OutWRte=0, InWRte=0 */
            disp.stor_ctl_mod = HEMS_CTL_MODE_OUT;
            disp.out_w_rte = 0;
            disp.in_w_rte = 0;
          } else {
            float avail_w = target_ceiling_w - base_grid_w;
            float target_charge_w = fminf(req_charge_w, avail_w);

            if (avail_w < min_charge_w) {
              /* Insufficient headroom: latch Hold-SoC to avoid boundary chatter
               */
              state->grid_hold_active = true;
              state->grid_hold_until_epoch =
                  telemetry->now_epoch + (time_t)HEMS_GRID_HOLD_COOLDOWN_S;
              disp.stor_ctl_mod = HEMS_CTL_MODE_OUT;
              disp.out_w_rte = 0;
              disp.in_w_rte = 0;
            } else {
              /* Deadband: keep previous charge command if actively charging,
               * delta is small, and total import stays safely within max_grid
               */
              if (active_charge_w > 0.0f && prev_cmd_w > 0.0f &&
                  fabsf(target_charge_w - prev_cmd_w) < HEMS_GRID_DEADBAND_W &&
                  prev_cmd_w <= req_charge_w &&
                  prev_cmd_w <= (float)max_charge &&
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
          /* Not grid-charging (or max_grid disabled): clear latch and apply
           * high household load AUTO assist override */
          state->grid_hold_active = false;
          state->grid_hold_until_epoch = 0;

          if (telemetry->ac_grid_power_w > (1.5f * -(float)cfg->max_energy)) {
            disp.out_w_rte = 0;
            disp.in_w_rte = 0;
            disp.stor_ctl_mod = HEMS_CTL_MODE_AUTO;
          }
        }
      }

      /* Off-Peak Heat-Pump DHW Pre-Heating before upcoming peak */
      if (cfg->enable_heatpump && is_single_step && has_next_peak &&
          (pd.start_offset - off) > 0 &&
          telemetry->dhw_setpoint_temp_c > -100.0f) {

        /* If sensor is disconnected (< 5.0C) or shorted (> 85.0C) while
         * boosted, reset */
        if ((telemetry->dhw_actual_temp_c < 5.0f ||
             telemetry->dhw_actual_temp_c > 85.0f) &&
            telemetry->dhw_setpoint_temp_c > 40.0f) {
          disp.dhw_update_req = true;
          disp.dhw_new_setpoint_c = 40.0f;
        }
        /* Normal Pre-Heating Logic */
        else if (telemetry->dhw_actual_temp_c > 35.0f &&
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

    disp.cur_demand_wh = cur_demand;
    state->schedule[slot_idx] = disp;

    if (disp.stor_ctl_mod == HEMS_CTL_MODE_OUT && disp.out_w_rte >= 0) {
      /* On SunSpec/Fronius, OUT with OutWRte >= 0 caps discharging to live
       * house deficit (0 W = Hold-SoC) while excess PV still charges. */
      float net_pv_wh = (slot_weighted_prod + rd->consume) * rem_hour_frac;
      if (net_pv_wh >= 0.0f) {
        sim_bat_netto += net_pv_wh;
      } else {
        float max_dis_wh = (float)disp.out_w_rte * rem_hour_frac;
        sim_bat_netto -= fminf(-net_pv_wh, max_dis_wh);
      }
    } else if (disp.stor_ctl_mod == HEMS_CTL_MODE_OUT ||
               disp.stor_ctl_mod == HEMS_CTL_MODE_BOTH) {
      /* Forced grid charging (OutWRte < 0) or forced grid export (BOTH). */
      sim_bat_netto += (-(float)disp.out_w_rte * rem_hour_frac);
    } else if (disp.stor_ctl_mod == HEMS_CTL_MODE_AUTO) {
      /* In Auto mode, PV covers house load, excess charges, deficit discharges
       */
      sim_bat_netto += ((slot_weighted_prod + rd->consume) * rem_hour_frac);
    }

    if (sim_bat_netto < 0.0f)
      sim_bat_netto = 0.0f;
    if (sim_bat_netto > max_cap_wh)
      sim_bat_netto = max_cap_wh;

    if (is_single_step) {
      break;
    }
    /* For full-horizon runs, subsequent slots evaluate full 60-minute hours */
    minute = 0;
  }

  return 0;
}