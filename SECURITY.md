# Security Policy

## Supported Versions

Only the latest release on the `master` branch is supported with security
updates.

## Reporting a Vulnerability

If you discover a security vulnerability in Sunny HEMS, please **do not** open
a public GitHub issue. Instead, report it privately:

- Open a [GitHub Security Advisory](https://github.com/wkampich/sunny-hems/security/advisories/new)
  on this repository, or
- Contact the maintainer directly via the email listed in the GitHub profile.

You will receive a response within 72 hours. We ask that you give us a
reasonable window to investigate and release a fix before public disclosure.

## Security Considerations

- **Secrets**: Never commit API tokens, Home Assistant long-lived tokens, or
  local IP addresses to the repository. Use environment variables
  (`HEMS_FORECAST_TOKEN`, `HEMS_HASS_TOKEN`, `HEMS_INFLUX_TOKEN`,
  `HEMS_COMMUNITY_TOKEN`, `HEMS_MARKETDATA_TOKEN`, `HEMS_INVERTER_TOKEN`,
  `HEMS_MODBUS_IP`) to inject secrets at runtime, e.g. via Docker secrets.
- **Network exposure**: The dashboard and CGI endpoint are designed for LAN
  use. Do not expose port 8080 to the public internet without additional
  authentication (e.g. reverse proxy with auth).
- **CGI endpoint**: `hems_control.cgi` accepts POST requests to override
  inverter control. It validates input strictly (body size, mode whitelist,
  power/duration bounds) but has no built-in authentication. Protect it at
  the network level.
