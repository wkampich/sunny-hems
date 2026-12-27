/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file services.h
 * @brief HTTP REST integrations (Fronius, aWATTar, Solcast, GeoSphere, HASS,
 * InfluxDB).
 */

#ifndef HEMS_SERVICES_H
#define HEMS_SERVICES_H

#include "../model/hems_types.h"
#include <sqlite3.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Endpoint URLs and credentials loaded from YAML configuration.
 */
typedef struct {
  char *modbus_ip;
  int modbus_port;
  char *forecast_url;
  char *forecast_token;
  char *marketdata_url;
  char *marketdata_token;
  char *community_url;
  char *community_token;
  char *geosphere_url;
  char *influx_url;
  char *influx_token;
  char *inverter_url_meter;
  char *inverter_url_power;
  char *inverter_token;
  char *hass_url_temp_actual;
  char *hass_url_temp_setpoint;
  char *hass_url_set_value;
  char *hass_token;
  bool dashboard_enabled;
} hems_endpoints_t;

int hems_service_read_inverter_http(const hems_endpoints_t *ep,
                                    float *out_ac_power_w, float out_flow_w[7]);

int hems_service_fetch_solcast(sqlite3 *db, const hems_endpoints_t *ep,
                               const hems_config_t *cfg);

int hems_service_fetch_dayahead_rates(sqlite3 *db, time_t now,
                                      const hems_endpoints_t *ep,
                                      const hems_config_t *cfg);

int hems_service_community_cb(int32_t max_power_w, int32_t bat_current_wh,
                              int32_t bat_feedin_wh, int32_t interval_min,
                              int32_t *out_discharge_energy_wh,
                              void *user_data);

int hems_service_read_dhw_temps(const hems_endpoints_t *ep, float *out_actual_c,
                                float *out_setpoint_c);

int hems_service_write_dhw_setpoint(const hems_endpoints_t *ep,
                                    float setpoint_c);

void hems_service_push_influx_power(const hems_endpoints_t *ep, float bat_soc,
                                    const float pv[4], float pwin_w,
                                    float pwout_w, float sun_wh,
                                    float fromgrid_wh, float togrid_wh,
                                    float rate);

void hems_service_push_influx_flow(const hems_endpoints_t *ep,
                                   const float flow_w[7]);

void hems_service_push_influx_energy(const hems_endpoints_t *ep,
                                     float estimated_wh,
                                     const float flow_sums_wh[7]);

int hems_service_fetch_geosphere(sqlite3 *db, time_t now,
                                 const hems_endpoints_t *ep);

#ifdef __cplusplus
}
#endif

#endif /* HEMS_SERVICES_H */