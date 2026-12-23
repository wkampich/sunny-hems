/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file sunspec_modbus.c
 * @brief Implementation of SunSpec Modbus TCP hardware abstraction.
 */

#include "sunspec_modbus.h"

#include <errno.h>
#include <math.h>
#include <modbus/modbus.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "../utils/log.h"

#define MODBUS_SLAVE_ID 1

/**
 * @brief Opens a connected Modbus TCP context with a 3-second response timeout.
 */
static modbus_t *open_session(const char *ip, int port) {
  if (!ip || port <= 0) {
    LOGERR("Invalid Modbus endpoint (%s:%d)", ip ? ip : "NULL", port);
    return NULL;
  }

  modbus_t *ctx = modbus_new_tcp(ip, port);
  if (!ctx) {
    LOGERR("Failed to allocate Modbus TCP context: %s", modbus_strerror(errno));
    return NULL;
  }

  /* Set 3-second timeout so a hung inverter never blocks the 1-minute cron job
   */
  modbus_set_response_timeout(ctx, 3, 0);

  if (modbus_set_slave(ctx, MODBUS_SLAVE_ID) == -1) {
    LOGERR("Invalid slave ID %d: %s", MODBUS_SLAVE_ID, modbus_strerror(errno));
    modbus_free(ctx);
    return NULL;
  }

  if (modbus_connect(ctx) == -1) {
    LOGERR("Modbus connection to %s:%d failed: %s", ip, port,
           modbus_strerror(errno));
    modbus_free(ctx);
    return NULL;
  }

  return ctx;
}

static void close_session(modbus_t *ctx) {
  if (ctx) {
    modbus_close(ctx);
    modbus_free(ctx);
  }
}

static int read_u16(modbus_t *ctx, int sunspec_addr, uint16_t *out_val) {
  uint16_t reg = 0;
  if (modbus_read_registers(ctx, sunspec_addr - 1, 1, &reg) == -1) {
    LOGERR("Modbus read u16 failed at reg %d: %s", sunspec_addr,
           modbus_strerror(errno));
    return -1;
  }
  *out_val = reg;
  return 0;
}

static int read_i16(modbus_t *ctx, int sunspec_addr, int16_t *out_val) {
  uint16_t reg = 0;
  if (modbus_read_registers(ctx, sunspec_addr - 1, 1, &reg) == -1) {
    LOGERR("Modbus read i16 failed at reg %d: %s", sunspec_addr,
           modbus_strerror(errno));
    return -1;
  }
  *out_val = (int16_t)reg;
  return 0;
}

static int write_u16_retry(modbus_t *ctx, int sunspec_addr, uint16_t val) {
  if (modbus_write_register(ctx, sunspec_addr - 1, val) == -1) {
    LOGWRN("Modbus write u16 failed at reg %d (%s), retrying in 1s...",
           sunspec_addr, modbus_strerror(errno));
    sleep(1);
    if (modbus_write_register(ctx, sunspec_addr - 1, val) == -1) {
      LOGERR("Modbus retry failed at reg %d: %s", sunspec_addr,
             modbus_strerror(errno));
      return -1;
    }
  }
  return 0;
}

static int write_i16_retry(modbus_t *ctx, int sunspec_addr, int16_t val) {
  return write_u16_retry(ctx, sunspec_addr, (uint16_t)val);
}

int hems_modbus_read_telemetry(const char *ip, int port, hems_config_t *cfg,
                               hems_modbus_telemetry_t *out_tel) {
  if (!cfg || !out_tel) {
    return -1;
  }

  modbus_t *ctx = open_session(ip, port);
  if (!ctx) {
    return -1;
  }

  int16_t dcw_sf = 0, chastate_sf = 0, ms_sf = 0;
  uint16_t pv_raw[4] = {0, 0, 0, 0};
  uint16_t bat_raw = 0, min_soc_raw = 0;

  /* Read scale factors and registers over the single open TCP session */
  (void)read_i16(ctx, SUNSPEC_REG_DCW_SF, &dcw_sf);
  (void)read_u16(ctx, SUNSPEC_REG_PV1_DCW, &pv_raw[0]);
  if (cfg->pv_count > 1)
    (void)read_u16(ctx, SUNSPEC_REG_PV2_DCW, &pv_raw[1]);
  if (cfg->pv_count > 2)
    (void)read_u16(ctx, SUNSPEC_REG_PV3_DCW, &pv_raw[2]);
  if (cfg->pv_count > 3)
    (void)read_u16(ctx, SUNSPEC_REG_PV4_DCW, &pv_raw[3]);

  (void)read_i16(ctx, SUNSPEC_REG_CHASTATE_SF, &chastate_sf);
  (void)read_u16(ctx, SUNSPEC_REG_CHASTATE, &bat_raw);

  (void)read_i16(ctx, SUNSPEC_REG_MIN_RSOC_SF, &ms_sf);
  if (read_u16(ctx, SUNSPEC_REG_MIN_RSOC, &min_soc_raw) == 0) {
    if (min_soc_raw > 100) {
      cfg->min_soc = (int32_t)((double)min_soc_raw * pow(10.0, (double)ms_sf));
    } else {
      cfg->min_soc = (int32_t)min_soc_raw;
    }
  }

  close_session(ctx);

  /* Apply SunSpec scale factors */
  float dc_scale = (float)pow(10.0, (double)dcw_sf);
  out_tel->pv_sum_w = 0.0f;
  for (int i = 0; i < 4; i++) {
    out_tel->pv_dc_w[i] =
        (i < cfg->pv_count) ? ((float)pv_raw[i] * dc_scale) : 0.0f;
    out_tel->pv_sum_w += out_tel->pv_dc_w[i];
  }

  out_tel->min_soc_pct = cfg->min_soc;
  out_tel->bat_soc_pct =
      (float)((double)bat_raw * pow(10.0, (double)chastate_sf));
  out_tel->bat_brutto_wh =
      (out_tel->bat_soc_pct * (float)cfg->t_wh_bat) / 100.0f;
  out_tel->bat_netto_wh =
      ((out_tel->bat_soc_pct - (float)cfg->min_soc) * (float)cfg->t_wh_bat) /
      100.0f;
  if (out_tel->bat_netto_wh < 0.0f) {
    out_tel->bat_netto_wh = 0.0f;
  }

  return 0;
}

int hems_modbus_log_dryrun(const char *log_file_path, const char *ip, int port,
                           uint16_t stor_ctl_mod, int16_t out_w_rte,
                           int16_t in_w_rte, uint16_t rvrt_tms, float rate,
                           double saved_wh) {
  const char *path = log_file_path;
  if (!path || path[0] == '\0') {
    path = getenv("HEMS_MODBUS_LOG_FILE");
    if (!path || path[0] == '\0') {
      path = "/home/modbus_commands.txt";
    }
  }

  FILE *fp = fopen(path, "a");
  if (!fp) {
    LOGERR("Could not open dry-run Modbus command log file: %s", path);
    return -1;
  }

  const char *action = "AUTO";
  if (stor_ctl_mod != 0) {
    if (out_w_rte < 0) {
      action = "CHARGE";
    } else if (out_w_rte > 0 && in_w_rte < 0) {
      action = "EXPORT";
    } else if (out_w_rte > 0) {
      action = "DISCHARGE";
    } else {
      action = "HOLD_SOC";
    }
  }

  fprintf(fp,
          "%s | DRY-RUN (control: no) | target=%s:%d | action=%-9s | "
          "reg40359(StorCtl_Mod)=%u | reg40366(OutWRte)=%6d W | "
          "reg40367(InWRte)=%6d W | reg40369(RvrtTms)=%4u s | "
          "rate=%6.2f | saved=%.1f Wh\n",
          log_time(), ip ? ip : "0.0.0.0", port, action, (unsigned)stor_ctl_mod,
          (int)out_w_rte, (int)in_w_rte, (unsigned)rvrt_tms, rate, saved_wh);

  fclose(fp);
  return 0;
}

int hems_modbus_write_dispatch(const char *ip, int port,
                               const hems_dispatch_t *dispatch, bool enable) {
  if (!dispatch) {
    return -1;
  }

  if (!enable) {
    (void)hems_modbus_log_dryrun(
        NULL, ip, port, (uint16_t)dispatch->stor_ctl_mod, dispatch->out_w_rte,
        dispatch->in_w_rte, dispatch->rvrt_tms, dispatch->rate,
        dispatch->saved_wh);
    LOGINF("%s", "logged simulated Modbus command to file.");
    return -1;
  }

  modbus_t *ctx = open_session(ip, port);
  if (!ctx) {
    return -1;
  }

  int16_t out_w = enable ? dispatch->out_w_rte : 0;
  int16_t in_w = enable ? dispatch->in_w_rte : 0;
  uint16_t rvrt_tms = enable ? dispatch->rvrt_tms : 0;
  uint16_t mode =
      enable ? (uint16_t)dispatch->stor_ctl_mod : (uint16_t)HEMS_CTL_MODE_AUTO;

  int rc = 0;
  rc |= write_i16_retry(ctx, SUNSPEC_REG_OUTWRTE, out_w);
  rc |= write_i16_retry(ctx, SUNSPEC_REG_INWRTE, in_w);
  rc |= write_u16_retry(ctx, SUNSPEC_REG_RVRTTMS, rvrt_tms);
  rc |= write_u16_retry(ctx, SUNSPEC_REG_STORCTL_MOD, mode);

  close_session(ctx);
  return (rc == 0) ? 0 : -1;
}

int hems_modbus_verify_dispatch(const char *ip, int port,
                                int16_t expected_out_w, bool *out_matches) {
  if (!out_matches) {
    return -1;
  }
  *out_matches = false;

  modbus_t *ctx = open_session(ip, port);
  if (!ctx) {
    return -1;
  }

  int16_t actual_out_w = 0;
  int rc = read_i16(ctx, SUNSPEC_REG_OUTWRTE, &actual_out_w);
  close_session(ctx);

  if (rc == 0) {
    *out_matches = (actual_out_w == expected_out_w);
  }
  return rc;
}