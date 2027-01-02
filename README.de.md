# Sunny Home Energy Management System (Deutsch)

> Ein leichtgewichtiges C-basiertes Model Predictive Control (MPC) Home Energy Management System (HEMS) für Fronius/SunSpec-Hybridwechselrichter, optimiert für eingebettete Umgebungen und containerisierte Bereitstellung.

> **English:** [README.md](README.md)

[![Lizenz: MIT](https://img.shields.io/badge/Lizenz-MIT-yellow.svg)](LICENSE)
[![C Standard](https://img.shields.io/badge/C-C11-blue.svg)](Makefile)
[![Docker Build](https://img.shields.io/badge/Docker-Alpine-success.svg)](Dockerfile)

---

## Überblick

**Sunny HEMS** ist ein Energiemanagement-Daemon, geschrieben in C. Er optimiert kontinuierlich den Lade- und Entladeplan Ihres Hausbatteriespeichers, indem er Day-Ahead-Stromspotpreise (z.B. aWATTar), hochaufgelöste Solarprognosen (z.B. Solcast), regionale Wetterstrahlungsdaten (GeoSphere Austria) und historische Verbrauchsmuster kombiniert.

Das System verfügt über eine atomare SQLite-Persistenzschicht, einen nativen FastCGI-Steuerungsendpunkt für Echtzeit-Web-Overrides und ein responsives Single-Page-Frontend-Dashboard, erstellt mit Chart.js.

<p align="center">
  <img src="docs/screenshot.png" alt="Sunny HEMS Dashboard">
</p>

---

## Hauptfunktionen

* **Model Predictive Control (MPC):** Berechnet einen optimierten rollierenden 48-Stunden-Horizont, identifiziert automatisch Hochpreis-Spitzenzeiten, prüft Netzladungen gegen konfigurierbare Wirkungsgrad- (`roundTripEff`) und Batterieverschleiß-Grenzen (`batteryWear`), verteilt Tal-Ladung und Spitzen-Entladung nach Merit-Order-Preisstufen (`cheapBand`, `strict`) und hält gespeicherte Energie bei Multi-Tal-Verschiebungen per Hold-SoC (`holdSpread`) zurück.
* **SunSpec Modbus TCP Treiber:** Kommuniziert direkt mit Fronius GEN24 und Symo Hybrid Wechselrichtern, um DC-String-Telemetrie, Batterie-Ladezustand (SoC) zu lesen und aktive Speichersteuerungsmodi zu schreiben (`StorCtl_Mod`, `OutWRte`, `InWRte`, `RvrtTms`).
* **Netzimport-Schutz & 15-Min-Lastwächter:** Bewertet jede Minute den Echtzeit-Netzimport (`P_Grid`), schaltet Tal-/Zwangsladung bei Überschreitung von `maxGrid` mit 3-minütiger Sperre und Hysterese auf Hold-SoC um, und nutzt einen persistierten 15-Minuten-Lastwächter (`demand_guard`) für ganztägige Batterie-Spitzenlastkappung mit anschließender Niedriglast-Kompensation.
* **Atomare Telemetrie, Web-Dashboard & Offline-Audit-Log:** Exportiert Live-Telemetrie und Zeitplandaten jede Minute atomar in `energy_data.js`, protokolliert jede Dispatch-Entscheidung samt Optimierer-Diagnose in `dispatch_log` und exportiert den Vortag um Mitternacht atomar als CSV (`dispatch_log_YYYY-MM-DD.txt`).
* **Manuelle Overrides & CGI-Steuerung:** Unterstützt Echtzeit-Web-Dashboard-Overrides (`hold_soc`, `force_charge`, `force_discharge`) über einen sicheren C-basierten FastCGI-Endpunkt (`hems_control.cgi`). Aktive manuelle Overrides umgehen immer den automatisierten `maxGrid`-Schutz.
* **Home Assistant & Wärmepumpen-Integration:** Moduliert automatisch die Solltemperatur der Warmwasser-Wärmepumpe, um in günstigen/Solarüberschuss-Zeiten vorzuheizen und bei Netz-Spitzenpreisen zurückzusetzen.
* **Energie-Community & InfluxDB-Unterstützung:** Integriert externe Energie-Community-Allokations-APIs und pusht Echtzeit-Zeitreihentelemetrie an InfluxDB.

---

## Technologie-Stack

* **Backend-Daemon:** Reines C (C11), kompiliert mit strikten Flags (`-Wall -Wextra -Wpedantic`).
* **Datenbank:** SQLite3 mit WAL (Write-Ahead Logging) Modus und automatischem 48-Stunden-Rolling-Retention-Pruning.
* **Web & CGI-Schnittstelle:** Nginx, `fcgiwrap` und ein eigenständiges C-FastCGI-Binary mit Jansson für JSON-Parsing.
* **Netzwerk & Protokolle:** `libmodbus` (Modbus TCP), `libcurl` (REST APIs), `libyaml` (Konfiguration).
* **Frontend:** HTML5, CSS3 und Chart.js.

---

## Repository-Struktur

```tree
├── src/
│   ├── main.c                  # 1-Minuten-Cron-Orchestrator & Hauptschleife
│   ├── core/                   # MPC-Optimierer, prädiktive Mathematik & Spitzenerkennung
│   ├── database/               # SQLite Schema-Init, Bulk-Loader & Telemetrie-Rollup
│   ├── drivers/                # Stark typisierter SunSpec Modbus TCP Treiber
│   ├── export/                 # Atomarer JavaScript Dashboard-Telemetrie-Exporter
│   ├── services/               # REST-API-Clients (Solcast, aWATTar, HASS, InfluxDB)
│   ├── config/                 # YAML-Konfigurationsparser & Umgebungsvariablen-Overrides
│   ├── cgi/                    # FastCGI Manueller Override-Handler
│   └── utils/                  # DST-sichere Datetime-Utilities & Logging
├── html/                       # Frontend-Dashboard (index.html)
├── Dockerfile                  # Multi-Stage Alpine Build & Runner Container
├── nginx.conf                  # Nginx-Konfiguration mit FastCGI-Proxy-Mapping
├── entrypoint.sh               # Multi-Service-Entrypoint (crond + fcgiwrap + nginx)
└── Makefile                    # Build-Regeln für Daemon- und CGI-Binaries
```

---

## Bereitstellung via Docker / Podman (Empfohlen)

Der einfachste Weg, Sunny HEMS zu betreiben, ist über das bereitgestellte Multi-Stage-Container-Image. Der Container bündelt den kompilierten C-Daemon, einen Cron-Scheduler zur minütlichen Ausführung und einen leichtgewichtigen Nginx-Server für das Web-Dashboard.

### 1. Image bauen
Sie können Docker oder Podman verwenden:
```bash
# Mit Docker
docker build -t sunny-hems .

# Mit Podman
podman build -t sunny-hems .
```

### 2. Verzeichnisse & Konfiguration vorbereiten
Erstellen Sie ein lokales Datenverzeichnis für die SQLite-Datenbank und bereiten Sie Ihre `conf.yml` vor (siehe Konfigurationsabschnitt unten).
```bash
mkdir -p ./data
touch ./data/solar.sqlite
```

### 3. Container starten
Mounten Sie Ihre Konfiguration und Datenbank und geben Sie Port 8080 für das Nginx-Dashboard frei:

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

*Das Dashboard ist nun unter `http://localhost:8080/` erreichbar.*

> **Sicherheitshinweis:** Das Dashboard und der CGI-Steuerungsendpunkt (`/cgi-bin/hems_control.cgi`) haben **keine eingebaute Authentifizierung**. Jeder, der Port 8080 erreichen kann, kann Ihre Telemetrie lesen und die Wechselrichtersteuerung überschreiben (Zwangsladen/-entladen). Nur in einem vertrauenswürdigen LAN freigeben. Wenn Sie Fernzugriff benötigen, schalten Sie einen authentifizierenden Reverse-Proxy (z.B. nginx mit Basic Auth, Authelia oder einen VPN/WireGuard-Tunnel) davor — niemals Port 8080 direkt ins Internet exponieren.

---

## Bauen aus dem Quellcode (Bare Metal)

Wenn Sie Sunny nativ auf Linux / Raspberry Pi OS ohne Container betreiben möchten:

### Build-Abhängigkeiten
```bash
sudo apt update
sudo apt install -y build-essential pkg-config \
                    libsqlite3-dev libjansson-dev libcurl4-openssl-dev \
                    libyaml-dev libmodbus-dev
```

### Kompilieren
```bash
# Repository klonen
git clone https://github.com/wkampich/sunny-hems.git
cd sunny-hems

# Über Makefile kompilieren
make clean && make -j$(nproc)

# Kompilierung prüfen
./sunny -h
```

## Datenbank-Schema & Speicher

Sunny HEMS verwendet eine einzelne SQLite3-Datenbank zur Speicherung von historischen Telemetriedaten, Wetterprognosen, manuellen Overrides und dem 48-Stunden-MPC-Zeitplan.

Innerhalb des Containers befindet sich diese Datenbank unter `/home/data/solar.sqlite`. Damit Ihre Daten Container-Updates und Neustarts überleben, **müssen** Sie diesen internen Pfad auf einen persistenten lokalen Ordner auf Ihrem Host (z.B. Ihre Synology NAS oder Linux-Server) per Volume-Bind-Mount abbilden:

```bash
# Beispiel Volume-Mapping im docker run Befehl:
-v /volume1/docker/sunny-hems/data:/home/data
```

### SQLite3 Schema
Die Datenbank nutzt Write-Ahead Logging (WAL) für sichere, nebenläufige atomare Schreibzugriffe. Nachfolgend das aktive Schema der Kern-Tabellen und Datenstrukturen:

```sql
-- 48-Stunden rollierender MPC-Zeitplan und Tarifdaten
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

-- SunSpec Modbus TCP Dispatch-Befehle pro Slot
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

-- Persistierter Max-Grid Hold-SoC Oszillationsschutz-Latch
CREATE TABLE grid_guard (
    id               INTEGER PRIMARY KEY CHECK (id = 1),
    hold_active      INTEGER NOT NULL DEFAULT 0,
    hold_until_epoch INTEGER NOT NULL DEFAULT 0
);

-- Persistierter 15-Minuten-Lastwächter (Spitzenlastkappung & Kompensation)
CREATE TABLE demand_guard (
    id                 INTEGER PRIMARY KEY CHECK (id = 1),
    bucket_start_epoch INTEGER NOT NULL DEFAULT 0,
    last_sample_epoch  INTEGER NOT NULL DEFAULT 0,
    grid_import_ws     REAL    NOT NULL DEFAULT 0.0,
    shave_active       INTEGER NOT NULL DEFAULT 0,
    demand_debt_wh     REAL    NOT NULL DEFAULT 0.0
);

-- Offline-Verifikationslog (täglicher CSV-Export um 00:00 nach dispatch_log_YYYY-MM-DD.txt)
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

-- Erkannte Strompreis-Spitzenzeitfenster
CREATE TABLE peak (
    id    INTEGER PRIMARY KEY,
    hfrom INTEGER,
    hto   INTEGER
);

-- FastCGI Echtzeit-Manuelle Steuerungs-Overrides
CREATE TABLE override (
    id            INTEGER PRIMARY KEY CHECK (id = 1),
    mode          TEXT NOT NULL DEFAULT 'auto',
    power_w       INTEGER NOT NULL DEFAULT 0,
    expires_epoch INTEGER NOT NULL DEFAULT 0,
    pending       INTEGER NOT NULL DEFAULT 0
);

-- Aggregierte historische Energie-Telemetrie (täglich/stündlich)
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

-- Hochaufgelöste Momentanleistungs-Metriken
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

-- Leistungsfluss-Durchschnitte und Aggregationen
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

-- Solcast API Solarertrags-Prognosen
CREATE TABLE forecast (
    date  TEXT PRIMARY KEY,
    day   TEXT,
    hour  INTEGER,
    epoch INTEGER,
    sun   REAL
);

-- GeoSphere API regionale Wetterdaten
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

## Konfiguration

Bevor Sie den Container starten, öffnen Sie `conf.yml` und aktualisieren Sie alle Beispiel-IP-Adressen (z.B. `192.168.1.50`), sodass sie Ihrem eigenen lokalen Netzwerk entsprechen. Alternativ können Sie `conf-example.yml` als Vorlage kopieren.

```yaml
# ==========================================
# Sunny HEMS Konfigurationsdatei (conf.yml)
# ==========================================

# ------------------------------------------
# Hardware & Wechselrichter-Einstellungen
# ------------------------------------------
modbusIP: "192.168.1.50"      # IPv4-Adresse Ihres Fronius/SunSpec Hybrid-Wechselrichters
modbusPort: 502               # TCP-Port für Modbus-Kommunikation (Standard: 502)
PVcount: 2                    # Anzahl aktiver MPPT DC-PV-String-Eingänge (1 bis 4)
WhBattery: 10000              # Nominale Gesamtkapazität Ihrer Speicherbatterie in Wattstunden (z.B. 10000 = 10 kWh)
maxChargeRate: 10240          # Nominale maximale physikalische Ladeleistung in Watt
maxDischargeRate: 10240       # Nominale maximale physikalische Entladeleistung in Watt
maxCharge: 40                 # Maximal erlaubtes Ladelimit in Prozent von maxChargeRate (z.B. 40 = 40%)
maxDischarge: 40              # Maximal erlaubtes Entladelimit in Prozent von maxDischargeRate

# ------------------------------------------
# Ökonomische & Preisparameter
# ------------------------------------------
forecastWeight: 80            # Solarprognose-Gewichtungsfaktor in Prozent (0 bis 100)
maxForcedCharging: 2500       # Basis-Leistungslimit in Watt für Zwangsladung bei negativen/ultra-niedrigen Spotpreisen
minHourlyRate: -5             # Spotmarkt-Schwellenwert (ct/kWh), unter dem Zwangsladung auslöst (als negativ geparst)
maxAverageRate: 150.0         # Oberes Sicherheits-Cap für den berechneten Fenster-Median-Strompreis
maxEnergy: -3000              # Plausibilitäts-Untergrenze für historischen Hausverbrauch in Wh (als negativ geparst)
maxGrid: 8000                 # Maximal erlaubter Netzimport in Watt während Netz-/Zwangsladung vor Umschaltung auf Hold-SoC (Standard: 8000, 0 = deaktiviert)
maxDemand15m: 9000            # Maximaler 15-Minuten-Durchschnitts-Netzimport in Watt für ganztägige Spitzenlastkappung (Standard: 9000, 0 = deaktiviert)
roundTripEff: 0.85            # AC-Wirkungsgrad von Batterie/Wechselrichter (0,50 bis 1,00, Standard: 0.85)
batteryWear: 25.0             # Batterieverschleiß- / Zykluskosten-Untergrenze in EUR/MWh (25.0 = 2,5 ct/kWh, 0 = deaktiviert)
cheapBand: 5.0                # Spotpreis-Band in EUR/MWh (5.0 = 0,5 ct/kWh) für Merit-Order-Stufenladung und -entladung
holdSpread: 10.0              # Mindest-Preisdifferenz Spitze vs. Tal in EUR/MWh (10.0 = 1,0 ct/kWh) für Hold-SoC

# ------------------------------------------
# Historische & Planungsparameter
# ------------------------------------------
history: 4                    # Anzahl der ausgewerteten historischen Wochen für das rollierende Verbrauchsprofil
intervall: 15                 # Sub-stündliches Kontrollschleifen-Intervall in Minuten (max: 30)

# ------------------------------------------
# Feature Flags (yes, no, auto)
# ------------------------------------------
control: yes                  # Hauptschalter für Modbus-Schreibzugriffe (yes = Live-Steuerung, no = nur Dry-Run-Logging)
strict: no                    # Merit-Order-Spitzenentladung (yes = striktes Hauslast-Budget, no = verfügbare Batteriekapazitäts-Reserve)
export: auto                  # Netzeinspeiseverhalten (y = erzwinge Export bei hohem SoC, auto = Community-gesteuert)
dashboard: yes                # Atomare JS-Telemetrie-Exporte (energy_data.js) für das Web-Dashboard aktivieren
simulation: yes               # Multi-Peak-Tal-Kostenverschiebungs-Simulationsalgorithmus aktivieren
heatpump: no                  # Home Assistant Warmwasser (DHW) Vorheiz-Integrationen aktivieren

# ------------------------------------------
# API-URLs & Authentifizierungs-Tokens
# ------------------------------------------
# Solcast: Solarprognosen
forecastUrl: "https://api.solcast.com.au/world_pv_power/forecasts?resource_id=YOUR_ID&format=json"
forecastToken: "Bearer YOUR_SOLCAST_KEY"

# aWATTar: Day-Ahead Stromspotmarktpreise (%s Platzhalter für Start/Ende-Epochen)
marketdataUrl: "https://api.awattar.at/v1/marketdata?start=%s&end=%s"
marketdataToken: ""

# Energie-Community: Batterie-Allokations-REST-Endpunkt
energyCommunityUrl: "https://example.com/api/community/allocate"
energyCommunityToken: "YOUR_COMMUNITY_TOKEN"

# GeoSphere Austria: Regionale Strahlungs- und Temperaturprognosen (cglo, tl)
geosphereUrl: "https://dataset.api.hub.geosphere.at/v1/station/historical/klima-v2-1h?parameters=cglo,tl&start=%s&end=%s"

# InfluxDB: Zeitreihen-Telemetrie-Senke
influxUrl: "http://127.0.0.1:8086/write?db=sunny"
influxToken: "YOUR_INFLUX_TOKEN"

# Fronius Solar API: Echtzeit-Leistungsfluss und Zähler-Endpunkte
inverterUrlPower: "http://192.168.1.50/solar_api/v1/GetPowerFlowRealtimeData.fcgi"
inverterUrlMeter: "http://192.168.1.50/solar_api/v1/GetMeterRealtimeData.cgi?Scope=System"
inverterToken: ""

# Home Assistant: Wärmepumpen-Boiler Temperatur-Tracking und Anpassung
hassUrlActual: "http://supervisor/core/api/states/sensor.luxtronik_gw_temperatur_brauchwarmwasser_ist"
hassUrlSetpoint: "http://supervisor/core/api/states/number.luxtronik_gw_soll_temperatur_brauchwarmwasser"
hassUrlSetValue: "http://supervisor/core/api/services/number/set_value"
hassToken: "YOUR_HASS_LONG_LIVED_TOKEN"
```

### Umgebungsvariablen-Overrides (Secrets)

Jedes Token- oder IP-Feld in `conf.yml` kann zur Laufzeit über Umgebungsvariablen überschrieben werden, die Vorrang vor den Werten in der Datei haben. Dadurch können Sie Secrets aus der `conf.yml` heraushalten und über Docker-Secrets oder `-e`-Flags injizieren:

| Umgebungsvariable | Überschreibt |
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
