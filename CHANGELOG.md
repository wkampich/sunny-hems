# Changelog

All notable changes to this project are documented in this file.
The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added
- Environment-variable secret injection: `HEMS_FORECAST_TOKEN`,
  `HEMS_MARKETDATA_TOKEN`, `HEMS_COMMUNITY_TOKEN`, `HEMS_INFLUX_TOKEN`,
  `HEMS_INVERTER_TOKEN`, `HEMS_HASS_TOKEN`, and `HEMS_MODBUS_IP` override
  the corresponding values in `conf.yml` when set.
- GitHub Actions CI workflow for build verification on push/PR.
- `LICENSE` (MIT), `CONTRIBUTING.md`, `SECURITY.md`, `CHANGELOG.md`.
- `HEALTHCHECK` instruction in Dockerfile.
- `charset utf-8` in nginx configuration for correct emoji rendering.

### Changed
- Boolean config flags (`control`, `strict`, `dashboard`, `simulation`,
  `heatpump`) now accept `Y`/`y` case-insensitively.
- `export: auto` now requires the exact string `auto` (previously any value
  starting with `a` matched).

### Fixed
- Removed dead commented-out code in `main.c` (Solcast fetch schedule).

## [0.1.0] - 2026-11-11

### Added
- Initial release: MPC optimizer, SunSpec Modbus TCP driver, SQLite
  persistence with WAL, atomic dashboard JS export, FastCGI override
  endpoint, Solcast/aWATTar/GeoSphere/InfluxDB/Home Assistant integrations,
  Docker multi-stage build, Nginx dashboard.
