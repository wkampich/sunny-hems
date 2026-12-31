/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file conf.h
 * @brief YAML configuration and environment variable loader interface.
 */

#ifndef HEMS_CONF_H
#define HEMS_CONF_H

#include "../model/hems_types.h"
#include "../services/services.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Default Hardware & Economic Constants */
#define HEMS_DEFAULT_MBUS_PORT 502
#define HEMS_DEFAULT_MAX_CHARGE_PCT 100
#define HEMS_DEFAULT_MAX_DCHARGE_PCT 100
#define HEMS_DEFAULT_MAX_CHARGE_W 5000
#define HEMS_DEFAULT_MAX_DCHARGE_W 5000
#define HEMS_DEFAULT_WH_BAT 10000
#define HEMS_DEFAULT_FORECAST_WEIGHT 100
#define HEMS_DEFAULT_FORECAST_VALUES 48
#define HEMS_DEFAULT_FORCED_CHARGING_W 2500
#define HEMS_DEFAULT_MIN_RATE (-5.0f)
#define HEMS_DEFAULT_MAX_AVG 150.0f
#define HEMS_DEFAULT_MIN_SOC 10
#define HEMS_DEFAULT_MAX_ENERGY (-3000)
#define HEMS_DEFAULT_MAX_GRID_W 8000
#define HEMS_DEFAULT_ROUND_TRIP_EFF 0.85f
#define HEMS_DEFAULT_BATTERY_WEAR_EUR_MWH 25.0f
#define HEMS_DEFAULT_CHEAP_BAND_EUR_MWH 5.0f
#define HEMS_DEFAULT_HOLD_SPREAD_EUR_MWH 10.0f
#define HEMS_DEFAULT_PV_COUNT 2
#define HEMS_DEFAULT_HISTORY_WEEKS 4
#define HEMS_DEFAULT_INTERVAL_MIN 15

/**
 * @brief Initializes `cfg` and `ep` with safe default parameters and NULL
 * pointers.
 *
 * @param cfg Pointer to domain configuration struct.
 * @param ep  Pointer to endpoints and credentials struct.
 */
void hems_config_init_defaults(hems_config_t *cfg, hems_endpoints_t *ep);

/**
 * @brief Parses a YAML configuration file and applies optional environment
 * overrides.
 *
 * Environment variables take precedence over YAML values so secrets can be
 * injected via Docker secrets or environment variables:
 *   HEMS_FORECAST_TOKEN, HEMS_MARKETDATA_TOKEN, HEMS_COMMUNITY_TOKEN,
 *   HEMS_INFLUX_TOKEN, HEMS_INVERTER_TOKEN, HEMS_HASS_TOKEN, HEMS_MODBUS_IP.
 *
 * @param path Path to the YAML configuration file.
 * @param cfg  Output domain configuration struct.
 * @param ep   Output endpoints struct.
 * @return 0 on success, -1 on file or parser error.
 */
int hems_config_load_yaml(const char *path, hems_config_t *cfg,
                          hems_endpoints_t *ep);

/**
 * @brief Frees all dynamically allocated strings inside `ep` and resets
 * pointers to NULL.
 *
 * @param ep Pointer to endpoints struct.
 */
void hems_config_free(hems_endpoints_t *ep);

#ifdef __cplusplus
}
#endif

#endif /* HEMS_CONF_H */