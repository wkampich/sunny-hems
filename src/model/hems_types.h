/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file hems_types.h
 * @brief Core domain data transfer objects (DTOs) and 48h ring buffer types for
 * HEMS.
 */

#ifndef HEMS_TYPES_H
#define HEMS_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Continuous rolling horizon size in hours (48 hours). */
#define HEMS_BUFFER_SIZE 48

/** @brief Default optimization look-ahead window in hours (24 hours). */
#define HEMS_LOOKAHEAD_HOURS 24

/** @brief Maximum historical records per (weekday, hour) bucket. */
#define HEMS_MAX_HISTORY_DEPTH 16

/** @brief Overhead safety multiplier for battery demand estimation
 * (legacy: 1.25). */
#define HEMS_DEMAND_OVERHEAD 1.25f

/** @brief Max-grid import oscillation guard tuning (1-minute cron cadence). */
#define HEMS_GRID_HOLD_COOLDOWN_S                                              \
  180                           /**< Minimum Hold-SoC latch duration [s] */
#define HEMS_GRID_HYST_W 500.0f /**< Release hysteresis below max_grid [W] */
#define HEMS_GRID_MARGIN_W                                                     \
  250.0f /**< Headroom safety margin below max_grid [W] */
#define HEMS_GRID_DEADBAND_W                                                   \
  150.0f /**< Minimum throttled charge-power step [W] */
#define HEMS_GRID_MIN_CHARGE_W                                                 \
  200.0f /**< Minimum useful throttled charge power [W] */

/* Rolling-horizon Min-Cost Flow (MCF) MPC solver limits & tuning */

/** @brief Graph vertices: N horizon slots + end-of-horizon + source + sink. */
#define MPC_MAX_NODES (HEMS_BUFFER_SIZE + 3)

/** @brief Max directed residual-graph edges (4 fwd/slot + endpoints, x2). */
#define MPC_MAX_EDGES ((HEMS_BUFFER_SIZE * 4 + 4) * 2)

/** @brief Per-hour carry tie-breaker [EUR/MWh]: charge late, discharge early.
 */
#define MPC_CARRY_EPS_EUR_MWH 0.02f

/** @brief Hard iteration cap for successive shortest augmenting paths. */
#define MPC_MAX_SSP_ITERS 512

/**
 * @brief SunSpec StorCtl_Mod bitfield modes for inverter battery dispatch.
 */
typedef enum {
  HEMS_CTL_MODE_AUTO = 0, /**< 0: Inverter automatic self-consumption */
  HEMS_CTL_MODE_CHA = 1,  /**< 1: Charge limit active */
  HEMS_CTL_MODE_OUT = 2,  /**< 2: Discharge/charge command via OutWRte active */
  HEMS_CTL_MODE_BOTH = 3  /**< 3: Simultaneous InWRte & OutWRte active */
} hems_ctl_mode_t;

/**
 * @brief System configuration parameters (parsed from YAML / environment).
 */
typedef struct {
  /* Hardware & Battery Limits */
  int32_t m_charge_p;  /**< Max charge percentage of nominal rate (0..100) */
  int32_t m_dcharge_p; /**< Max discharge percentage of nominal rate (0..100) */
  int32_t m_charge_rate_w;  /**< Nominal max charge power [W] */
  int32_t m_dcharge_rate_w; /**< Nominal max discharge power [W] */
  int32_t t_wh_bat;         /**< Total nominal battery capacity [Wh] */
  int32_t min_soc;          /**< Minimum reserve SoC [%] read from inverter */
  int32_t pv_count;         /**< Active MPPT string count (1..4) */

  /* Economic & Prediction Parameters */
  int32_t forecast_weight; /**< Solar forecast weight factor [0..200 %] */
  int32_t forced_charging; /**< Base for neg./low-price forced charging [W] */
  float min_rate;          /**< Threshold rate for forced charging (negative) */
  float max_avg;           /**< Upper cap on median rate threshold */
  int32_t max_energy;      /**< Floor for historical load [Wh, negative] */
  int32_t max_grid;        /**< Max forced loading [W, positive, 0=off] */
  int32_t max_demand_15m_w; /**< Max 15-min average power [W] */
  float round_trip_eff;     /**< AC/hybrid round-trip efficiency (0.50..1.00) */
  float battery_wear_eur_mwh; /**< Cycle degradation cost [€/MWh] (>= 0.0) */
  float cheap_band_eur_mwh;   /**< Flat-power charging & flex band [€/MWh] */
  float hold_spread_eur_mwh;  /**< Max price bump [€/MWh] smoothed before
                                 Hold-SoC */
  int32_t history;         /**< Number of historical weeks to average (1..16) */
  int32_t interval_min;    /**< Control loop interval [min] (0, 5, .. 30) */
  int32_t lookahead_hours; /**< Look-ahead horizon (12..24 h, default 24) */

  /* Feature Flags (replaces fragile char* "yes"/"no" comparisons) */
  bool enable_control; /**< Master switch for active Modbus register writes */
  bool strict_discharging; /**< Cap discharge strictly to predicted deficit vs.
                              flex headroom */
  bool enable_export;      /**< Force grid export on high SoC */
  bool auto_export; /**< Export only when authorized by energy community API */
  bool enable_simulation;    /**< Multi-peak valley load-shifting simulation */
  bool enable_heatpump;      /**< Home Assistant DHW heat-pump pre-heating */
  bool compat_legacy_bounds; /**< legacy SQL (from, to] boundary behavior */
} hems_config_t;

/**
 * @brief Single hourly slot inside the 48-hour circular ring buffer.
 */
typedef struct {
  time_t epoch_hour; /**< UTC epoch aligned to start of hour (epoch - epoch %
                        3600) */
  int32_t
      local_hour;  /**< Local clock hour (0..23) for logging/legacy reference */
  int32_t weekday; /**< Local weekday (0=Sun .. 6=Sat) */
  bool valid;      /**< True if this slot contains valid market/forecast data */

  /* Market & Energy Predictions */
  float rate;    /**< Day-ahead electricity price */
  float produce; /**< Weighted solar forecast [Wh, >= 0] */
  float consume; /**< Predicted household consumption [Wh, <= 0] */
  float buy;     /**< Normalized charging weight [0.0 .. 2.0] */
  float sell;    /**< Normalized discharging weight [0.0 .. 2.0] */
  float average; /**< Window median price threshold (capped at max_avg) */
} hems_slot_t;

/**
 * @brief Contiguous high-price peak period over the active horizon.
 *
 * Indices `start_offset` and `end_offset` are relative offsets (0 ..
 * horizon_len) from the base epoch of the optimization run, making all range
 * math immune to midnight rollovers and DST shifts.
 */
typedef struct {
  int32_t start_offset; /**< Inclusive start offset [hours from base_epoch] */
  int32_t end_offset;   /**< Exclusive end offset [hours from base_epoch] */
  int32_t
      legacy_from_hour; /**< Local start hour (0..23) for legacy logging/SQL */
  int32_t legacy_to_hour; /**< Local end hour (0..23) for legacy logging/SQL */
  bool is_peak; /**< True if the evaluated hour falls inside this peak */

  float sum_diff; /**< Net deficit sum: sum(consume + produce * weight) < 0 */
  float sum_consume; /**< Total consumption during peak [Wh, <= 0] */
  float sum_produce; /**< Total solar production during peak [Wh, >= 0] */
  float sum_buy;     /**< Sum of buy weights across period */
  float sum_sell;    /**< Sum of sell weights across period */
} hems_peak_period_t;

/**
 * @brief Multi-peak valley cost simulation record.
 */
typedef struct {
  int32_t start_offset; /**< Peak start offset relative to base_epoch */
  int32_t end_offset;   /**< Peak end offset relative to base_epoch */
  float diff;           /**< Peak consumption demand [Wh, <= 0] */
  float avgrate; /**< Mean electricity rate in the preceding off-peak valley */
  double costs[3]; /**< Simulated charging cost [ct] for peak k, k+1, k+2 */
} hems_sim_entry_t;

/**
 * @brief Real-time plant telemetry snapshot passed into the optimizer.
 */
typedef struct {
  time_t now_epoch;     /**< Current timestamp (UTC epoch) */
  int32_t local_hour;   /**< Current local hour (0..23) */
  int32_t local_minute; /**< Current local minute (0..59) */

  float bat_soc_pct;     /**< Current battery SoC [0.0 .. 100.0 %] */
  float bat_brutto_wh;   /**< Gross battery energy [Wh] */
  float bat_netto_wh;    /**< Usable battery energy above min_soc [Wh] */
  float pv_power_w;      /**< Current total DC PV power [W] */
  float ac_grid_power_w; /**< Current grid meter power [W] (+import, -export) */
  float bat_charge_w;    /**< Current battery charging power [W, >= 0] from
                            flow_w[0] */
  float bat_discharge_w; /**< Current battery discharging power [W, >= 0] from
                            flow_w[0] */

  /* Optional Home Assistant DHW telemetry */
  float
      dhw_actual_temp_c; /**< Current domestic hot water temperature [deg C] */
  float dhw_setpoint_temp_c; /**< Current DHW target setpoint [deg C] */
} hems_telemetry_t;

/**
 * @brief Output dispatch command for a single hourly slot.
 */
typedef struct {
  time_t epoch_hour;            /**< UTC epoch of the target hour */
  int32_t local_hour;           /**< Local hour (0..23) */
  hems_ctl_mode_t stor_ctl_mod; /**< SunSpec register 40359 (StorCtl_Mod) */
  int16_t
      out_w_rte; /**< SunSpec register 40366 (OutWRte: +discharge, -charge) */
  int16_t in_w_rte; /**< SunSpec register 40367 (InWRte: negative for export) */
  uint16_t rvrt_tms;   /**< SunSpec register 40369 (InOutWRte_RvrtTms [s]) */
  float rate;          /**< Electricity rate for this slot */
  double saved_wh;     /**< Tracked reserved battery energy [Wh] */
  float cur_demand_wh; /**< Remaining horizon net deficit [Wh, <= 0] */
  bool is_peak;        /**< True if slot was classified as peak */

  /* Heat pump setpoint recommendation */
  bool dhw_update_req; /**< True if heat-pump DHW setpoint should be updated */
  float dhw_new_setpoint_c; /**< Recommended DHW temperature setpoint [deg C] */

  /* Offline verification / dispatch_log diagnostics */
  char mode_reason[24]; /**< Decision tag (e.g. 'valley_charge', 'demand_shave')
                         */
  float avg_peak_rate;  /**< Target peak rate used for gating [EUR/MWh] */
  float max_profitable_rate; /**< (avg_peak_rate - wear) * rte [EUR/MWh] */
  float shifted_load_wh;     /**< Multi-valley shifted load [Wh] */
  float pred_pv_w;           /**< Weighted PV forecast for this slot [W] */
  float pred_cons_w;         /**< Predicted household load for this slot [W] */
  float avg15_grid_w;   /**< Current 15-min bucket average grid import [W] */
  float demand_debt_wh; /**< Remaining shaved battery debt [Wh] */
} hems_dispatch_t;

/**
 * @brief Historical load bucket for pure-RAM consumption estimation.
 */
typedef struct {
  float samples[7][24][HEMS_MAX_HISTORY_DEPTH]; /**< [weekday 0..6][hour
                                                   0..23][recency 0..N-1] */
  uint8_t count[7][24]; /**< Valid sample count per (weekday, hour) */
} hems_load_history_t;

/**
 * @brief 15-minute average grid import cap state (persisted in SQLite).
 */
typedef struct {
  time_t
      bucket_start_epoch; /**< Wall-clock 15-min boundary: now - (now % 900) */
  time_t last_sample_epoch; /**< Timestamp of last 1-min integration */
  double grid_import_ws;    /**< Accumulated grid import [Watt-seconds] */
  bool shave_active;        /**< Hysteresis latch for active peak shaving */
  float demand_debt_wh; /**< Battery Wh discharged by shaving, pending refill */
} hems_demand_guard_t;

/**
 * @brief Complete in-memory state for the 48-hour HEMS optimization pipeline.
 */
typedef struct {
  hems_slot_t
      ring[HEMS_BUFFER_SIZE]; /**< 48h circular buffer of market & solar data */
  hems_dispatch_t schedule[HEMS_BUFFER_SIZE]; /**< 48h circular buffer of
                                                 dispatch outputs */
  hems_peak_period_t
      peaks[HEMS_BUFFER_SIZE]; /**< Contiguous peak periods in active window */
  size_t peak_count;           /**< Number of valid entries in `peaks` */
  float window_min_rate;       /**< Minimum rate across active window */
  float window_max_rate;       /**< Maximum rate across active window */
  float window_mean_rate;      /**< Mean rate across active window */
  float window_median_rate;    /**< Median rate across active window */

  /* Persisted max-grid Hold-SoC oscillation guard state */
  bool grid_hold_active;        /**< True while latched in max-grid Hold-SoC */
  time_t grid_hold_until_epoch; /**< Earliest UTC epoch to release Hold-SoC
                                   latch */

  /* Persisted 15-minute rolling-bucket demand guard state */
  hems_demand_guard_t demand_guard;
} hems_state_t;

/**
 * @brief Peak demand slice used for legacy marginal valley-to-peak arbitrage.
 *
 * @note Retained for backwards compatibility; superseded by the rolling-horizon
 *       Min-Cost Flow solver (`mpc_plan_t`).
 */
typedef struct {
  float rate;    /**< Raw spot price [EUR/MWh]. */
  float need_wh; /**< Predicted uncovered net deficit [Wh]. */
} arb_peak_slot_t;

/**
 * @brief Valley supply slice used for legacy marginal valley-to-peak arbitrage.
 *
 * @note Retained for backwards compatibility; superseded by the rolling-horizon
 *       Min-Cost Flow solver (`mpc_plan_t`).
 */
typedef struct {
  size_t slot_idx;   /**< Ring buffer index. */
  size_t orig_order; /**< Chronological position for tie-breaking. */
  float rate;        /**< Raw spot price [EUR/MWh]. */
  float cap_wh;      /**< Max chargeable energy `max_charge_w * hours` [Wh]. */
} arb_valley_slot_t;

/**
 * @brief Directed residual-graph edge for the MPC Min-Cost Flow network.
 *
 * Edges are inserted in forward/reverse pairs (`fwd` at an even index, `rev` at
 * `fwd ^ 1`) so residual augmentation updates both directions in O(1).
 */
typedef struct {
  int to;         /**< Destination vertex index (`0 .. MPC_MAX_NODES - 1`) */
  int next;       /**< Next edge index in adjacency list, or `-1` for end */
  float cap;      /**< Remaining residual capacity [Wh] */
  float orig_cap; /**< Initial forward capacity [Wh] (0 for reverse edges) */
  float cost;     /**< Marginal unit cost [EUR/MWh] (negative for value) */
} mpc_edge_t;

/**
 * @brief Static-allocation adjacency-list flow network for horizon MPC.
 *
 * Uses zero heap allocations so `mpc_solve_horizon()` runs deterministically on
 * embedded targets.
 */
typedef struct {
  int head[MPC_MAX_NODES];         /**< Head edge index per vertex (`-1` if
                                      empty) */
  mpc_edge_t edges[MPC_MAX_EDGES]; /**< Contiguous edge pool (fwd/rev pairs) */
  int edge_count;                  /**< Number of allocated directed edges */
} mpc_graph_t;

/**
 * @brief Contiguous rolling-horizon inputs and optimal battery dispatch plan.
 *
 * Indexed chronologically from the active hour (`0 .. count - 1`) across
 * midnight boundaries without calendar-day partitioning.
 */
typedef struct {
  int32_t count; /**< Valid contiguous horizon length (`0 .. HEMS_BUFFER_SIZE`)
                  */
  float hours[HEMS_BUFFER_SIZE];  /**< Effective slot duration [h]
                                     (`rem_hour_frac` at slot 0, `1.0` later) */
  float rate[HEMS_BUFFER_SIZE];   /**< Raw day-ahead spot price [EUR/MWh] */
  float pv_w[HEMS_BUFFER_SIZE];   /**< Effective PV generation [W] (blended live
                                     at slot 0, weighted forecast later) */
  float cons_w[HEMS_BUFFER_SIZE]; /**< Predicted household load [W, <= 0] */
  float surplus_wh[HEMS_BUFFER_SIZE]; /**< Net PV surplus energy [Wh, >= 0] */
  float deficit_wh[HEMS_BUFFER_SIZE]; /**< Net household deficit [Wh, >= 0] */
  float chg_cap_wh[HEMS_BUFFER_SIZE]; /**< Max grid-charge energy [Wh] */
  float dis_cap_wh[HEMS_BUFFER_SIZE]; /**< Max useful discharge energy [Wh] */
  float chg_wh[HEMS_BUFFER_SIZE];     /**< Planned grid-charge energy [Wh] */
  float dis_wh[HEMS_BUFFER_SIZE];     /**< Planned discharge energy [Wh] */
  float soc_wh[HEMS_BUFFER_SIZE + 1]; /**< Simulated usable battery energy [Wh]
                                         at slot boundaries (`0 .. count`) */
} mpc_plan_t;

/**
 * @brief Slot index and spot price pair used for sorting valley charge tiers.
 */
typedef struct {
  int32_t idx; /**< Horizon slot offset (`0 .. plan->count - 1`) */
  float rate;  /**< Raw spot price [EUR/MWh] for ascending merit order */
} mpc_slot_order_t;

/**
 * @brief Optional callback for querying external energy-community export
 * allocation.
 *
 * Decouples HTTP/network I/O from the pure mathematical optimizer so unit tests
 * can inject deterministic mocks.
 */
typedef int (*hems_community_cb_t)(int32_t max_power_w, int32_t bat_current_wh,
                                   int32_t bat_feedin_wh, int32_t interval_min,
                                   int32_t *out_discharge_energy_wh,
                                   void *user_data);

#ifdef __cplusplus
}
#endif

#endif /* HEMS_TYPES_H */