/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file sunspec_modbus.h
 * @brief Strongly-typed SunSpec Modbus TCP driver for Fronius/SunSpec
 * inverters.
 */

#ifndef HEMS_SUNSPEC_MODBUS_H
#define HEMS_SUNSPEC_MODBUS_H

#include <stdbool.h>
#include <stdint.h>

#include "../model/hems_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* SunSpec 1-based register addresses used by Fronius GEN24 / Symo Hybrid */
#define SUNSPEC_REG_DCW_SF 40268      /**< DC Power scale factor (SunSSF) */
#define SUNSPEC_REG_PV1_DCW 40285     /**< MPPT 1 DC Power [W] */
#define SUNSPEC_REG_PV2_DCW 40305     /**< MPPT 2 DC Power [W] */
#define SUNSPEC_REG_PV3_DCW 40325     /**< MPPT 3 DC Power [W] */
#define SUNSPEC_REG_PV4_DCW 40345     /**< MPPT 4 DC Power [W] */
#define SUNSPEC_REG_STORCTL_MOD 40359 /**< Storage Control Mode bitfield */
#define SUNSPEC_REG_MIN_RSOC 40361    /**< Minimum reserve SoC */
#define SUNSPEC_REG_CHASTATE 40362    /**< Currently available energy [%] */
#define SUNSPEC_REG_OUTWRTE 40366     /**< Max discharge/charge rate */
#define SUNSPEC_REG_INWRTE 40367      /**< Max charge/export rate */
#define SUNSPEC_REG_RVRTTMS                                                    \
  40369 /**< Timeout period for charge/discharge [s] */
#define SUNSPEC_REG_MIN_RSOC_SF 40375 /**< Scale factor for min SoC */
#define SUNSPEC_REG_CHASTATE_SF 40376 /**< Scale factor for charge state */

/**
 * @brief Raw DC and battery telemetry read in a single Modbus TCP session.
 */
typedef struct {
  float pv_dc_w[4];    /**< Scaled DC power for PV strings 1..4 [W] */
  float pv_sum_w;      /**< Total DC PV power [W] */
  float bat_soc_pct;   /**< Scaled battery State of Charge [0..100 %] */
  float bat_brutto_wh; /**< Gross battery energy [Wh] */
  float bat_netto_wh;  /**< Net usable battery energy above min_soc [Wh] */
  int32_t min_soc_pct; /**< Current inverter minimum reserve SoC [%] */
} hems_modbus_telemetry_t;

/**
 * @brief Reads PV MPPT strings, battery SoC, and min_soc in a single TCP
 * connection.
 *
 * @param ip      Inverter IPv4 address.
 * @param port    Modbus TCP port (typically 502).
 * @param cfg     Active HEMS configuration (provides `pv_count` and
 * `t_wh_bat`).
 * @param out_tel Output telemetry struct.
 * @return 0 on success, -1 on connection or register read error.
 */
int hems_modbus_read_telemetry(const char *ip, int port, hems_config_t *cfg,
                               hems_modbus_telemetry_t *out_tel);

/**
 * @brief Writes active battery dispatch registers (OutWRte, InWRte, RvrtTms,
 * StorCtl_Mod).
 *
 * @param ip       Inverter IPv4 address.
 * @param port     Modbus TCP port.
 * @param dispatch Computed dispatch command for the current slot.
 * @param enable   If false, resets inverter registers to automatic
 * (`StorCtl_Mod = 0`).
 * @return 0 on success, -1 on failure.
 */
int hems_modbus_write_dispatch(const char *ip, int port,
                               const hems_dispatch_t *dispatch, bool enable);

/**
 * @brief Verifies that the inverter's active `OutWRte` register matches the
 * target schedule.
 *
 * @param ip             Inverter IPv4 address.
 * @param port           Modbus TCP port.
 * @param expected_out_w Expected `OutWRte` register value (`int16_t`).
 * @param out_matches    Set to `true` if the inverter register matches
 * `expected_out_w`.
 * @return 0 on successful read, -1 on Modbus communication error.
 */
int hems_modbus_verify_dispatch(const char *ip, int port,
                                int16_t expected_out_w, bool *out_matches);

#ifdef __cplusplus
}
#endif

#endif /* HEMS_SUNSPEC_MODBUS_H */