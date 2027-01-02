# Sunny Home Energy Management System

> A lightweight C-based Model Predictive Control (MPC) Home Energy Management System (HEMS) designed for Fronius/SunSpec hybrid inverters, optimized for embedded environments and containerized deployment.

> **Deutsch:** [README.de.md](README.de.md)

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
[![C Standard](https://img.shields.io/badge/C-C11-blue.svg)](Makefile)
[![Docker Build](https://img.shields.io/badge/Docker-Alpine-success.svg)](Dockerfile)

---

## Overview

**Sunny HEMS** is an energy management daemon written in C. It continuously optimizes household battery charging and discharging schedules by combining day-ahead electricity spot prices (e.g. aWATTar), high-resolution solar generation forecasts (e.g. Solcast), regional weather radiation data (GeoSphere Austria), and historical consumption patterns.

The system features an atomic SQLite persistence layer, a native FastCGI control endpoint for real-time web overrides, and a responsive single-page frontend dashboard built with Chart.js.

<p align="center">
  <img src="docs/screenshot.png" alt="Sunny HEMS Dashboard">
</p>

---

## Key Features

* **Model Predictive Control (MPC):** Computes an optimized 48-hour rolling horizon schedule, automatically identifying high-price peak periods, gating grid charging by configurable round-trip efficiency (`roundTripEff`) and battery wear (`batteryWear`), allocating valley charging and peak discharging by merit-order price tiers (`cheapBand`, `strict`), and preserving stored energy via off-peak Hold-SoC (`holdSpread`) across multi-valley shifts.
* **SunSpec Modbus TCP Driver:** Directly communicates with Fronius GEN24 and Symo Hybrid inverters to read DC string telemetry, battery State of Charge (SoC), and write active storage control modes (`StorCtl_Mod`, `OutWRte`, `InWRte`, `RvrtTms`).
* **Grid Import Protection & 15-Min Demand Guard:** Evaluates real-time grid import (`P_Grid`) every minute, switching valley/forced grid charging to Hold-SoC (`StorCtl_Mod=OUT`, `OutWRte=0`, `InWRte=0`) with a 3-minute cooldown latch and hysteresis when import exceeds `maxGrid`, while a persisted 15-minute rolling-bucket `demand_guard` provides all-day battery peak shaving and low-load capacity compensation.
* **Atomic Telemetry, Web Dashboard & Offline Audit Log:** Exports live telemetry and schedule states into an atomic JavaScript file (`energy_data.js`) every minute, logs every dispatch decision and optimizer diagnostic to `dispatch_log`, and atomically exports the previous day as CSV (`dispatch_log_YYYY-MM-DD.txt`) at midnight.
* **Manual Overrides & CGI Control:** Supports real-time web dashboard overrides (`hold_soc`, `force_charge`, `force_discharge`) via a secure C-based FastCGI endpoint (`hems_control.cgi`). Active manual overrides always bypass the automated `maxGrid` guard.
* **Home Assistant & Heat-Pump Integration:** Automatically modulates domestic hot water (DHW) heat-pump temperature setpoints to pre-heat during cheap/solar-surplus hours and reset during grid peak pricing.
* **Energy Community & InfluxDB Support:** Integrates with external energy community allocation APIs and pushes real-time time-series telemetry to InfluxDB.

---

## Technology Stack

* **Backend Daemon:** Pure C (C11), compiled with strict flags (`-Wall -Wextra -Wpedantic`).
* **Database:** SQLite3 with WAL (Write-Ahead Logging) mode and automatic 48-hour rolling retention pruning.
* **Web & CGI Interface:** Nginx, `fcgiwrap`, and a standalone C FastCGI binary using Jansson for JSON parsing.
* **Networking & Protocols:** `libmodbus` (Modbus TCP), `libcurl` (REST APIs), `libyaml` (configuration).
* **Frontend:** HTML5, CSS3, and Chart.js.

---

## Repository Structure

```tree
├── src/
│   ├── main.c                  # 1-minute cron orchestrator & main loop
│   ├── core/                   # MPC optimizer, predictive math & peak detection
│   ├── database/               # SQLite schema init, bulk loader & telemetry rollup
│   ├── drivers/                # Strongly-typed SunSpec Modbus TCP driver
│   ├── export/                 # Atomic JavaScript dashboard telemetry exporter
│   ├── services/               # REST API clients (Solcast, aWATTar, HASS, InfluxDB)
│   ├── config/                 # YAML configuration parser & environment overrides
│   ├── cgi/                    # FastCGI manual override handler
│   └── utils/                  # DST-safe datetime utilities & logging
├── html/                       # Frontend dashboard (index.html)
├── Dockerfile                  # Multi-stage Alpine build & runner container
├── nginx.conf                  # Nginx configuration with FastCGI proxy mapping
├── entrypoint.sh               # Multi-service entrypoint (crond + fcgiwrap + nginx)
└── Makefile                    # Build rules for daemon and CGI binaries
```

---

## Deployment via Docker / Podman (Recommended)

The easiest way to run Sunny HEMS is via the provided multi-stage container image. The container bundles the compiled C daemon, a cron scheduler to run it every minute, and a lightweight Nginx server to host the web dashboard.

### 1. Build the Image
You can use either Docker or Podman:
```bash
# Using Docker
docker build -t sunny-hems .

# Using Podman
podman build -t sunny-hems .
```

### 2. Prepare Directories & Configuration
Create a local data directory for the SQLite database and prepare your `conf.yml` (see configuration section below).
```bash
mkdir -p ./data
touch ./data/solar.sqlite
```

### 3. Run the Container
Mount your configuration and database, and expose port 8080 for the Nginx dashboard:

**Docker:**
```bash
docker run -d \
  --name sunny-hems \
  --restart unless-stopped \
  -p 8080:8080 \
  -v $(pwd)/conf.yml:/home/conf.yml:ro \
  -v $(pwd)/data:/home/data \
  sunny-hems
```

**Podman:**
```bash
podman run -d \
  --name sunny-hems \
  -p 8080:8080 \
  -v $(pwd)/conf.yml:/home/conf.yml:ro,Z \
  -v $(pwd)/data:/home/data:Z \
  sunny-hems
```

*The dashboard will now be available at `http://localhost:8080/`.*

> **Security Warning:** The dashboard and the CGI control endpoint (`/cgi-bin/hems_control.cgi`) have **no built-in authentication**. Anyone who can reach port 8080 can read your telemetry and override inverter control (force charge/discharge). Only expose this on a trusted LAN. If you need remote access, place an authenticating reverse proxy (e.g. nginx with basic auth, Authelia, or a VPN/WireGuard tunnel) in front of it — never expose port 8080 directly to the internet.

---

## Building from Source (Bare Metal)

If you prefer to run Sunny natively on Linux / Raspberry Pi OS without containers:

### Build Dependencies
```bash
sudo apt update
sudo apt install -y build-essential pkg-config \
                    libsqlite3-dev libjansson-dev libcurl4-openssl-dev \
                    libyaml-dev libmodbus-dev
```

### Compile
```bash
# Clone the repository
git clone https://github.com/wkampich/sunny-hems.git
cd sunny-hems

# Compile via Makefile
make clean && make -j$(nproc)

# Verify compilation
./sunny -h
```

## Database Schema & Storage

Sunny HEMS relies on a single SQLite3 database to store historical telemetry, weather forecasts, manual overrides, and the 48-hour MPC schedule. 

Inside the container, this database is located at `/home/data/solar.sqlite`. To ensure your data survives container updates and restarts, you **must** map this internal path to a persistent local folder on your host machine (e.g., your Synology NAS or Linux server) using a volume bind mount:

```bash
# Example volume mapping in your docker run command:
-v /volume1/docker/sunny-hems/data:/home/data
```

### SQLite3 Schema
The database utilizes Write-Ahead Logging (WAL) for safe, concurrent atomic writes. Below is the active schema representing the core tables and data structures:

```sql
-- 48-hour rolling MPC schedule and rate data
CREATE TABLE rate (
    slot       INTEGER PRIMARY KEY CHECK (slot >= 0 AND slot < 48),
    epoch_hour INTEGER NOT NULL,
    date       TEXT,
    day        TEXT,
    hour       INTEGER,
    rate       REAL,
    produce    REAL,
    consume    REAL,
    buy        REAL,
    sell       REAL,
    average    REAL
);

-- SunSpec Modbus TCP dispatch commands per slot
CREATE TABLE control (
    slot              INTEGER PRIMARY KEY CHECK (slot >= 0 AND slot < 48),
    epoch_hour        INTEGER NOT NULL,
    day               TEXT,
    hour              INTEGER,
    StorCtl_Mod       INTEGER,
    OutWRte           INTEGER,
    InWRte            INTEGER,
    InOutWRte_RvrtTms INTEGER,
    rate              REAL,
    saved             REAL
);

-- Persisted max-grid Hold-SoC oscillation guard latch
CREATE TABLE grid_guard (
    id               INTEGER PRIMARY KEY CHECK (id = 1),
    hold_active      INTEGER NOT NULL DEFAULT 0,
    hold_until_epoch INTEGER NOT NULL DEFAULT 0
);

-- Persisted 15-minute rolling-bucket demand guard state
CREATE TABLE demand_guard (
    id                 INTEGER PRIMARY KEY CHECK (id = 1),
    bucket_start_epoch INTEGER NOT NULL DEFAULT 0,
    last_sample_epoch  INTEGER NOT NULL DEFAULT 0,
    grid_import_ws     REAL    NOT NULL DEFAULT 0.0,
    shave_active       INTEGER NOT NULL DEFAULT 0,
    demand_debt_wh     REAL    NOT NULL DEFAULT 0.0
);

-- Offline verification log (exported daily at 00:00 to dispatch_log_YYYY-MM-DD.txt)
CREATE TABLE dispatch_log (
    epoch               INTEGER PRIMARY KEY,
    date                TEXT NOT NULL,
    slot                INTEGER NOT NULL,
    is_peak             INTEGER NOT NULL,
    mode_reason         TEXT NOT NULL,
    stor_ctl_mod        INTEGER NOT NULL,
    out_w_rte           INTEGER NOT NULL,
    in_w_rte            INTEGER NOT NULL,
    rvrt_tms            INTEGER NOT NULL,
    rate                REAL,
    avg_peak_rate       REAL,
    max_profitable_rate REAL,
    shifted_load_wh     REAL,
    cur_demand_wh       REAL,
    bat_soc_pct         REAL,
    bat_netto_wh        REAL,
    saved_wh            REAL,
    ac_grid_w           REAL,
    pv_w                REAL,
    pred_pv_w           REAL,
    pred_cons_w         REAL,
    avg15_grid_w        REAL,
    demand_debt_wh      REAL
);
CREATE INDEX idx_dispatch_log_date ON dispatch_log(date);

-- Detected electricity peak pricing windows
CREATE TABLE peak (
    id    INTEGER PRIMARY KEY,
    hfrom INTEGER,
    hto   INTEGER
);

-- FastCGI real-time manual control overrides
CREATE TABLE override (
    id            INTEGER PRIMARY KEY CHECK (id = 1),
    mode          TEXT NOT NULL DEFAULT 'auto',
    power_w       INTEGER NOT NULL DEFAULT 0,
    expires_epoch INTEGER NOT NULL DEFAULT 0,
    pending       INTEGER NOT NULL DEFAULT 0
);

-- Aggregated historical energy telemetry (daily/hourly)
CREATE TABLE energy (
    date           TEXT PRIMARY KEY,
    day            TEXT,
    hour           INTEGER,
    estimated      REAL,
    produced       REAL,
    import         REAL,
    export         REAL,
    rate           REAL,
    akku_charge    REAL,
    akku_discharge REAL,
    grid_to        REAL,
    grid_from      REAL,
    load_consumer  REAL,
    load_generator REAL,
    pv_production  REAL,
    weekday        INTEGER,
    grad           REAL,
    temp           REAL
);

-- High-resolution instantaneous power metrics
CREATE TABLE power (
    date     TEXT PRIMARY KEY,
    day      TEXT,
    hour     INTEGER,
    epoch    INTEGER,
    bat      REAL,
    pv1      REAL,
    pv2      REAL,
    pvsum    REAL,
    pwin     REAL,
    pwout    REAL,
    sun      REAL,
    fromgrid REAL,
    togrid   REAL,
    rate     REAL
);
CREATE INDEX idx_power_epoch ON power(epoch);

-- Power flow averages and aggregations
CREATE TABLE flow (
    date           TEXT PRIMARY KEY,
    day            TEXT,
    hour           INTEGER,
    epoch          INTEGER,
    akku_charge    REAL,
    akku_discharge REAL,
    grid_to        REAL,
    grid_from      REAL,
    load_consumer  REAL,
    load_generator REAL,
    pv_production  REAL
);

-- Solcast API solar yield predictions
CREATE TABLE forecast (
    date  TEXT PRIMARY KEY,
    day   TEXT,
    hour  INTEGER,
    epoch INTEGER,
    sun   REAL
);

-- GeoSphere API regional weather data
CREATE TABLE radiation (
    date  TEXT PRIMARY KEY,
    day   TEXT,
    hour  INTEGER,
    epoch INTEGER,
    grad  REAL,
    temp  REAL
);
```

---

## Configuration

Before running the container, open `conf.yml` and update all example IP addresses (e.g., `192.168.1.50`) to reflect your own local network setup.

```yaml
# ==========================================
# Sunny HEMS Configuration File (conf.yml)
# ==========================================

# ------------------------------------------
# Hardware & Inverter Settings
# ------------------------------------------
modbusIP: "192.168.1.50"      # IPv4 address of your Fronius/SunSpec hybrid inverter
modbusPort: 502               # TCP port for Modbus communication (default: 502)
PVcount: 2                    # Number of active MPPT DC photovoltaic string inputs (1 to 4)
WhBattery: 10000              # Total nominal capacity of your storage battery in Watt-hours (e.g., 10000 = 10 kWh)
maxChargeRate: 10240          # Nominal maximum physical battery charging power in Watts
maxDischargeRate: 10240       # Nominal maximum physical battery discharging power in Watts
maxCharge: 40                 # Maximum allowed charging limit as a percentage of maxChargeRate (e.g., 40 = 40%)
maxDischarge: 40              # Maximum allowed discharging limit as a percentage of maxDischargeRate

# ------------------------------------------
# Economic & Pricing Parameters
# ------------------------------------------
forecastWeight: 80            # Solar forecast weight factor in percent (0 to 100)
maxForcedCharging: 2500       # Base power limit in Watts for forced charging at negative/ultra-low spot prices
minHourlyRate: -5             # Spot market rate threshold (ct/kWh) below which forced charging triggers (parsed as negative)
maxAverageRate: 150.0         # Upper safety cap applied to the calculated window median electricity rate
maxEnergy: -3000              # Plausibility floor limit for historical household load consumption in Wh (parsed as negative)
maxGrid: 8000                 # Maximum allowed grid import in Watts during grid/forced charging before switching to Hold-SoC (default: 8000, 0 = disabled)
maxDemand15m: 9000            # Maximum 15-minute average grid import in Watts for all-day battery peak shaving (default: 9000, 0 = disabled)
roundTripEff: 0.85            # Battery/inverter AC round-trip efficiency (0.50 to 1.00, default: 0.85)
batteryWear: 25.0             # Battery degradation / cycle cost floor in EUR/MWh (25.0 = 2.5 ct/kWh, 0 = disabled)
cheapBand: 5.0                # Spot price band in EUR/MWh (5.0 = 0.5 ct/kWh) for tiered merit-order charging/discharging
holdSpread: 10.0              # Min peak-vs-valley spread in EUR/MWh (10.0 = 1.0 ct/kWh) to hold existing SoC

# ------------------------------------------
# Historical & Scheduling Parameters
# ------------------------------------------
history: 4                    # Number of historical weeks evaluated for the rolling average consumption profile
intervall: 15                 # Sub-hour control loop execution interval in minutes (max: 30)

# ------------------------------------------
# Feature Flags (yes, no, auto)
# ------------------------------------------
control: yes                  # Master switch for Modbus writes (yes = live control, no = dry-run logging only)
strict: no                    # Peak merit-order discharging (yes = strict household-load budget cap, no = available battery capacity headroom)
export: auto                  # Grid export behavior (y = force export on high SoC, auto = community-managed auto-export)
dashboard: yes                # Enable atomic JS telemetry exports (energy_data.js) for the web dashboard
simulation: yes               # Enable multi-peak valley cost-shifting simulation algorithm
heatpump: no                  # Enable Home Assistant domestic hot water (DHW) pre-heating integrations

# ------------------------------------------
# API URLs & Authentication Tokens
# ------------------------------------------
# Solcast: Solar generation forecasts
forecastUrl: "https://api.solcast.com.au/world_pv_power/forecasts?resource_id=YOUR_ID&format=json"
forecastToken: "Bearer YOUR_SOLCAST_KEY"

# aWATTar: Day-ahead electricity spot market prices (%s placeholders for start/end epochs)
marketdataUrl: "https://api.awattar.at/v1/marketdata?start=%s&end=%s"
marketdataToken: ""

# Energy Community: Battery allocation REST endpoint
energyCommunityUrl: "https://example.com/api/community/allocate"
energyCommunityToken: "YOUR_COMMUNITY_TOKEN"

# GeoSphere Austria: Regional radiation and temperature forecasts (cglo, tl)
geosphereUrl: "https://dataset.api.hub.geosphere.at/v1/station/historical/klima-v2-1h?parameters=cglo,tl&start=%s&end=%s"

# InfluxDB: Telemetry time-series database sink
influxUrl: "http://127.0.0.1:8086/write?db=sunny"
influxToken: "YOUR_INFLUX_TOKEN"

# Fronius Solar API: Real-time power flow and meter endpoints
inverterUrlPower: "http://192.168.1.50/solar_api/v1/GetPowerFlowRealtimeData.fcgi"
inverterUrlMeter: "http://192.168.1.50/solar_api/v1/GetMeterRealtimeData.cgi?Scope=System"
inverterToken: ""

# Home Assistant: Heat-pump boiler temperature tracking and adjustment
hassUrlActual: "http://supervisor/core/api/states/sensor.luxtronik_gw_temperatur_brauchwarmwasser_ist"
hassUrlSetpoint: "http://supervisor/core/api/states/number.luxtronik_gw_soll_temperatur_brauchwarmwasser"
hassUrlSetValue: "http://supervisor/core/api/services/number/set_value"
hassToken: "YOUR_HASS_LONG_LIVED_TOKEN"
```

### Environment Variable Overrides (Secrets)

Any token or IP field in `conf.yml` can be overridden at runtime via environment variables, which take precedence over the file values. This lets you keep secrets out of `conf.yml` and inject them via Docker secrets or `-e` flags:

| Environment Variable | Overrides |
|---|---|
| `HEMS_FORECAST_TOKEN` | `forecastToken` |
| `HEMS_MARKETDATA_TOKEN` | `marketdataToken` |
| `HEMS_COMMUNITY_TOKEN` | `energyCommunityToken` |
| `HEMS_INFLUX_TOKEN` | `influxToken` |
| `HEMS_INVERTER_TOKEN` | `inverterToken` |
| `HEMS_HASS_TOKEN` | `hassToken` |
| `HEMS_MODBUS_IP` | `modbusIP` |

```bash
docker run -d -p 8080:8080 \
  -e HEMS_FORECAST_TOKEN="Bearer xxx" \
  -e HEMS_HASS_TOKEN="yyy" \
  -v $(pwd)/conf.yml:/home/conf.yml:ro \
  -v $(pwd)/data:/home/data \
  sunny-hems
```