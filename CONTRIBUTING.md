# Contributing to Sunny HEMS

Thank you for your interest in contributing. This document describes how to
report issues, suggest features, and submit pull requests.

## Reporting Bugs

Open an issue on GitHub with:
- A clear description of the problem
- Steps to reproduce
- Expected vs. actual behavior
- Your environment (OS, container vs. bare metal, inverter model)
- Relevant log output (set `LOGDEBUG=1` and `LOGTIME=1`)

## Suggesting Features

Open an issue describing the use case and proposed behavior. Please check
existing issues first to avoid duplicates.

## Pull Requests

1. Fork the repository and create a feature branch from `master`.
2. Make your changes with clear, focused commits.
3. Ensure the project compiles cleanly: `make clean && make -j$(nproc)`
   (requires `libsqlite3-dev libjansson-dev libcurl4-openssl-dev libyaml-dev libmodbus-dev`).
4. Test your changes against your own setup if possible.
5. Open a pull request with a description of what changed and why.

## Code Style

- C11, compiled with `-Wall -Wextra -Wpedantic` (no warnings).
- 2-space indentation, snake_case for functions and variables.
- All public functions documented with Doxygen-style comments.
- Use prepared statements for all SQLite queries.
- Never log or commit secrets, tokens, or local IP addresses.

## License

By contributing, you agree that your contributions will be licensed under
the [MIT License](LICENSE).
