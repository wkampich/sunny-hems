/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file http_client.h
 * @brief Memory-safe libcurl HTTP/HTTPS client wrapper.
 */

#ifndef HEMS_HTTP_CLIENT_H
#define HEMS_HTTP_CLIENT_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HEMS_HTTP_USER_AGENT "sunny-hems/2.0"
#define HEMS_CTYPE_JSON "Content-Type: application/json"
#define HEMS_CTYPE_TEXT "Content-Type: text/plain; charset=utf-8"

/**
 * @brief Performs an HTTP/HTTPS GET request and writes the body into a newly
 * allocated buffer.
 *
 * Caller is responsible for calling `free(*out_response)` when non-NULL.
 *
 * @param url          Target endpoint URL.
 * @param auth_token   Optional authentication token (if prefixed with `"Bearer
 * "`, sent as-is; otherwise sent as `"Authorization: Token <auth_token>"`). May
 * be NULL.
 * @param timeout_sec  Request timeout in seconds.
 * @param tls_verify   If true, enforces strict TLS certificate verification
 * (`CURLOPT_SSL_VERIFYPEER = 1L`).
 * @param out_response Output pointer receiving heap-allocated null-terminated
 * response string.
 * @return Number of bytes received (> 0) on HTTP 2xx success, or -1 on
 * network/HTTP error.
 */
int hems_http_get(const char *url, const char *auth_token, long timeout_sec,
                  bool tls_verify, char **out_response);

/**
 * @brief Performs an HTTP/HTTPS POST request with a payload body.
 *
 * Caller is responsible for calling `free(*out_response)` when non-NULL.
 *
 * @param url          Target endpoint URL.
 * @param auth_token   Optional authentication token. May be NULL.
 * @param content_type Header string (e.g. `HEMS_CTYPE_JSON`). Defaults to
 * `HEMS_CTYPE_TEXT` if NULL.
 * @param body         Null-terminated request payload.
 * @param timeout_sec  Request timeout in seconds.
 * @param tls_verify   If true, enforces strict TLS certificate verification.
 * @param out_response Output pointer receiving heap-allocated null-terminated
 * response string.
 * @return Number of bytes received (>= 0) on HTTP 2xx success, or -1 on
 * network/HTTP error.
 */
int hems_http_post(const char *url, const char *auth_token,
                   const char *content_type, const char *body, long timeout_sec,
                   bool tls_verify, char **out_response);

#ifdef __cplusplus
}
#endif

#endif /* HEMS_HTTP_CLIENT_H */