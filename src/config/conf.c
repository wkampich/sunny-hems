/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file conf.c
 * @brief Memory-safe YAML and environment configuration loader for HEMS.
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <yaml.h>

#include "../model/hems_types.h"
#include "../services/services.h"
#include "../utils/log.h"
#include "conf.h"

/**
 * @brief Safely frees an existing dynamically allocated string and duplicates a
 * new one.
 *
 * @param dest Double pointer to the destination string buffer.
 * @param src Null-terminated source string to duplicate (may be NULL).
 */
static void replace_str(char **dest, const char *src) {
  if (*dest) {
    free(*dest);
    *dest = NULL;
  }
  if (src) {
    *dest = strdup(src);
  }
}

/**
 * @brief Overrides a string field with the value of an environment variable,
 * if that variable is set and non-empty.
 *
 * Allows secrets (API tokens, passwords) to be injected via environment
 * variables (e.g. Docker secrets) instead of being stored in conf.yml.
 *
 * @param dest   Double pointer to the destination string field.
 * @param env_name Name of the environment variable to check.
 */
static void override_from_env(char **dest, const char *env_name) {
  const char *val = getenv(env_name);
  if (val && val[0] != '\0') {
    replace_str(dest, val);
  }
}

/**
 * @brief Applies environment-variable overrides for all secret/token fields.
 *
 * Called after YAML parsing so that env vars always take precedence over
 * values in the config file.
 *
 * @param ep Pointer to the endpoints structure.
 */
static void apply_env_overrides(hems_endpoints_t *ep) {
  override_from_env(&ep->forecast_token, "HEMS_FORECAST_TOKEN");
  override_from_env(&ep->marketdata_token, "HEMS_MARKETDATA_TOKEN");
  override_from_env(&ep->community_token, "HEMS_COMMUNITY_TOKEN");
  override_from_env(&ep->influx_token, "HEMS_INFLUX_TOKEN");
  override_from_env(&ep->inverter_token, "HEMS_INVERTER_TOKEN");
  override_from_env(&ep->hass_token, "HEMS_HASS_TOKEN");
  override_from_env(&ep->modbus_ip, "HEMS_MODBUS_IP");
}

/**
 * @brief Initializes domain configuration and endpoint structures with safe
 * default values.
 *
 * @param cfg Pointer to domain configuration struct.
 * @param ep Pointer to endpoints and credentials struct.
 */
void hems_config_init_defaults(hems_config_t *cfg, hems_endpoints_t *ep) {
  memset(cfg, 0, sizeof(*cfg));
  memset(ep, 0, sizeof(*ep));

  ep->modbus_port = HEMS_DEFAULT_MBUS_PORT;
  cfg->m_charge_p = HEMS_DEFAULT_MAX_CHARGE_PCT;
  cfg->m_dcharge_p = HEMS_DEFAULT_MAX_DCHARGE_PCT;
  cfg->m_charge_rate_w = HEMS_DEFAULT_MAX_CHARGE_W;
  cfg->m_dcharge_rate_w = HEMS_DEFAULT_MAX_DCHARGE_W;
  cfg->t_wh_bat = HEMS_DEFAULT_WH_BAT;
  cfg->forecast_weight = HEMS_DEFAULT_FORECAST_WEIGHT;
  cfg->forced_charging = HEMS_DEFAULT_FORCED_CHARGING_W;
  cfg->min_rate = HEMS_DEFAULT_MIN_RATE;
  cfg->max_avg = HEMS_DEFAULT_MAX_AVG;
  cfg->min_soc = HEMS_DEFAULT_MIN_SOC;
  cfg->max_energy = HEMS_DEFAULT_MAX_ENERGY;
  cfg->max_grid = HEMS_DEFAULT_MAX_GRID_W;
  cfg->max_demand_15m_w = 9000;
  cfg->round_trip_eff = HEMS_DEFAULT_ROUND_TRIP_EFF;
  cfg->battery_wear_eur_mwh = HEMS_DEFAULT_BATTERY_WEAR_EUR_MWH;
  cfg->cheap_band_eur_mwh = HEMS_DEFAULT_CHEAP_BAND_EUR_MWH;
  cfg->hold_spread_eur_mwh = HEMS_DEFAULT_HOLD_SPREAD_EUR_MWH;
  cfg->pv_count = HEMS_DEFAULT_PV_COUNT;
  cfg->history = HEMS_DEFAULT_HISTORY_WEEKS;
  cfg->interval_min = HEMS_DEFAULT_INTERVAL_MIN;
  cfg->lookahead_hours = HEMS_LOOKAHEAD_HOURS;
  cfg->enable_control = true;
}

/**
 * @brief Frees all dynamically allocated strings inside the endpoints
 * structure.
 *
 * @param ep Pointer to the endpoints structure to clean up.
 */
void hems_config_free(hems_endpoints_t *ep) {
  if (!ep) {
    return;
  }
  replace_str(&ep->modbus_ip, NULL);
  replace_str(&ep->forecast_url, NULL);
  replace_str(&ep->forecast_token, NULL);
  replace_str(&ep->marketdata_url, NULL);
  replace_str(&ep->marketdata_token, NULL);
  replace_str(&ep->community_url, NULL);
  replace_str(&ep->community_token, NULL);
  replace_str(&ep->geosphere_url, NULL);
  replace_str(&ep->influx_url, NULL);
  replace_str(&ep->influx_token, NULL);
  replace_str(&ep->inverter_url_meter, NULL);
  replace_str(&ep->inverter_url_power, NULL);
  replace_str(&ep->inverter_token, NULL);
  replace_str(&ep->hass_url_temp_actual, NULL);
  replace_str(&ep->hass_url_temp_setpoint, NULL);
  replace_str(&ep->hass_url_set_value, NULL);
  replace_str(&ep->hass_token, NULL);
}

/**
 * @brief Case-insensitive check whether a string starts with 'y' (yes/true).
 */
static bool is_yes(const char *val) {
  return val && (val[0] == 'y' || val[0] == 'Y');
}

/**
 * @brief Strictly parses a finite float within `[min_val, max_val]`.
 *
 * Keeps `*dest` unchanged and logs an error on invalid or out-of-range input.
 */
static void parse_clamped_float(const char *key, const char *val, float min_val,
                                float max_val, float *dest) {
  char *endptr = NULL;
  float parsed = strtof(val, &endptr);
  if (endptr != val && *endptr == '\0' && isfinite(parsed) &&
      parsed >= min_val && parsed <= max_val) {
    *dest = parsed;
  } else {
    LOGERR("Invalid %s '%s' (expected %.2f..%.2f), keeping default %.2f", key,
           val, (double)min_val, (double)max_val, (double)*dest);
  }
}

/**
 * @brief Parses a YAML configuration file using LibYAML and populates
 * configuration structures.
 *
 * After YAML parsing, environment variables (HEMS_FORECAST_TOKEN,
 * HEMS_HASS_TOKEN, etc.) override any token/secret values so that secrets
 * can be injected via Docker secrets or env vars without writing them to
 * the config file.
 *
 * @param path File path to the YAML configuration file.
 * @param cfg  Output configuration struct.
 * @param ep   Output endpoints struct.
 * @return int 0 on success, -1 on file or parser error.
 */
int hems_config_load_yaml(const char *path, hems_config_t *cfg,
                          hems_endpoints_t *ep) {
  if (!path || !cfg || !ep) {
    return -1;
  }

  FILE *fh = fopen(path, "r");
  if (!fh) {
    LOGERR("Cannot open configuration file: %s", path);
    return -1;
  }

  yaml_parser_t parser;
  yaml_token_t token;
  memset(&token, 0, sizeof(token));

  if (!yaml_parser_initialize(&parser)) {
    fclose(fh);
    return -1;
  }
  yaml_parser_set_input_file(&parser, fh);

  int state = 0;
  int parse_rc = 0;
  char current_key[64] = {0};
  bool done = false;

  while (!done) {
    if (!yaml_parser_scan(&parser, &token)) {
      LOGERR("YAML syntax error in '%s' (line %zu): %s", path,
             parser.problem_mark.line + 1,
             parser.problem ? parser.problem : "unknown error");
      parse_rc = -1;
      break;
    }

    switch (token.type) {
    case YAML_STREAM_END_TOKEN:
      done = true;
      break;
    case YAML_KEY_TOKEN:
      state = 0;
      break;
    case YAML_VALUE_TOKEN:
      state = 1;
      break;
    case YAML_SCALAR_TOKEN: {
      const char *val = (const char *)token.data.scalar.value;
      if (state == 0) {
        strncpy(current_key, val, sizeof(current_key) - 1);
        current_key[sizeof(current_key) - 1] = '\0';
      } else {
        if (!strcmp(current_key, "forecastUrl"))
          replace_str(&ep->forecast_url, val);
        else if (!strcmp(current_key, "forecastToken"))
          replace_str(&ep->forecast_token, val);
        else if (!strcmp(current_key, "marketdataUrl"))
          replace_str(&ep->marketdata_url, val);
        else if (!strcmp(current_key, "marketdataToken"))
          replace_str(&ep->marketdata_token, val);
        else if (!strcmp(current_key, "energyCommunityUrl"))
          replace_str(&ep->community_url, val);
        else if (!strcmp(current_key, "energyCommunityToken"))
          replace_str(&ep->community_token, val);
        else if (!strcmp(current_key, "geosphereUrl"))
          replace_str(&ep->geosphere_url, val);
        else if (!strcmp(current_key, "influxUrl"))
          replace_str(&ep->influx_url, val);
        else if (!strcmp(current_key, "influxToken"))
          replace_str(&ep->influx_token, val);
        else if (!strcmp(current_key, "inverterUrlMeter"))
          replace_str(&ep->inverter_url_meter, val);
        else if (!strcmp(current_key, "inverterUrlPower"))
          replace_str(&ep->inverter_url_power, val);
        else if (!strcmp(current_key, "inverterToken"))
          replace_str(&ep->inverter_token, val);
        else if (!strcmp(current_key, "hassUrlActual"))
          replace_str(&ep->hass_url_temp_actual, val);
        else if (!strcmp(current_key, "hassUrlSetpoint"))
          replace_str(&ep->hass_url_temp_setpoint, val);
        else if (!strcmp(current_key, "hassUrlSetValue"))
          replace_str(&ep->hass_url_set_value, val);
        else if (!strcmp(current_key, "hassToken"))
          replace_str(&ep->hass_token, val);
        else if (!strcmp(current_key, "modbusIP"))
          replace_str(&ep->modbus_ip, val);
        else if (!strcmp(current_key, "modbusPort"))
          ep->modbus_port = atoi(val);
        else if (!strcmp(current_key, "maxCharge"))
          cfg->m_charge_p = atoi(val);
        else if (!strcmp(current_key, "maxDischarge"))
          cfg->m_dcharge_p = atoi(val);
        else if (!strcmp(current_key, "maxChargeRate"))
          cfg->m_charge_rate_w = atoi(val);
        else if (!strcmp(current_key, "maxDischargeRate"))
          cfg->m_dcharge_rate_w = atoi(val);
        else if (!strcmp(current_key, "WhBattery"))
          cfg->t_wh_bat = atoi(val);
        else if (!strcmp(current_key, "forecastWeight")) {
          cfg->forecast_weight = atoi(val);
          if (cfg->forecast_weight > 200)
            cfg->forecast_weight = 200;
          if (cfg->forecast_weight < 0)
            cfg->forecast_weight = 0;
        } else if (!strcmp(current_key, "maxForcedCharging"))
          cfg->forced_charging = atoi(val);
        else if (!strcmp(current_key, "minHourlyRate"))
          cfg->min_rate = (float)(-abs(atoi(val)));
        else if (!strcmp(current_key, "maxAverageRate"))
          cfg->max_avg = (float)atof(val);
        else if (!strcmp(current_key, "maxEnergy"))
          cfg->max_energy = -abs(atoi(val));
        else if (!strcmp(current_key, "maxGrid")) {
          char *endptr = NULL;
          long parsed = strtol(val, &endptr, 10);
          if (endptr != val && *endptr == '\0' && parsed > 0 &&
              parsed <= INT32_MAX) {
            cfg->max_grid = (int32_t)parsed;
          } else if (endptr != val && *endptr == '\0' && parsed == 0) {
            cfg->max_grid = 0; /* 0 = disabled */
          } else {
            LOGERR("Invalid maxGrid '%s', keeping default %d", val,
                   cfg->max_grid);
          }
        } else if (!strcmp(current_key, "maxDemand15m")) {
          char *endptr = NULL;
          long parsed = strtol(val, &endptr, 10);
          if (endptr != val && *endptr == '\0' && parsed >= 0 &&
              parsed <= INT32_MAX) {
            cfg->max_demand_15m_w = (int32_t)parsed; /* 0 = disabled */
          } else {
            LOGERR("Invalid maxDemand15m '%s', keeping default %d", val,
                   cfg->max_demand_15m_w);
          }
        } else if (!strcmp(current_key, "roundTripEff")) {
          parse_clamped_float("roundTripEff", val, 0.50f, 1.00f,
                              &cfg->round_trip_eff);
        } else if (!strcmp(current_key, "batteryWear")) {
          parse_clamped_float("batteryWear", val, 0.0f, 200.0f,
                              &cfg->battery_wear_eur_mwh);
        } else if (!strcmp(current_key, "cheapBand")) {
          parse_clamped_float("cheapBand", val, 0.0f, 100.0f,
                              &cfg->cheap_band_eur_mwh);
        } else if (!strcmp(current_key, "holdSpread")) {
          parse_clamped_float("holdSpread", val, 0.0f, 200.0f,
                              &cfg->hold_spread_eur_mwh);
        } else if (!strcmp(current_key, "PVcount"))
          cfg->pv_count = atoi(val);
        else if (!strcmp(current_key, "history"))
          cfg->history = atoi(val);
        else if (!strcmp(current_key, "intervall")) {
          cfg->interval_min = atoi(val);
          if (cfg->interval_min > 30)
            cfg->interval_min = 30;
        } else if (!strcmp(current_key, "control"))
          cfg->enable_control = is_yes(val);
        else if (!strcmp(current_key, "strict"))
          cfg->strict_discharging = is_yes(val);
        else if (!strcmp(current_key, "export")) {
          cfg->enable_export = is_yes(val);
          cfg->auto_export = (strcmp(val, "auto") == 0);
        } else if (!strcmp(current_key, "dashboard"))
          ep->dashboard_enabled = is_yes(val);
        else if (!strcmp(current_key, "simulation"))
          cfg->enable_simulation = is_yes(val);
        else if (!strcmp(current_key, "heatpump"))
          cfg->enable_heatpump = is_yes(val);
      }
      break;
    }
    default:
      break;
    }

    yaml_token_delete(&token);
  }

  yaml_parser_delete(&parser);
  fclose(fh);

  /* Environment variables override YAML values for secrets and modbus IP */
  apply_env_overrides(ep);

  return parse_rc;
}
