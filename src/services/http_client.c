/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file http_client.c
 * @brief Implementation of libcurl GET/POST client wrapper.
 */

#define _POSIX_C_SOURCE 200809L

#include "http_client.h"

#include <curl/curl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../utils/log.h"

/* Hard upper bound for downloaded HTTP bodies to prevent OOM on misbehaving
 * servers */
#define HEMS_HTTP_MAX_BODY_SIZE (2U * 1024U * 1024U)

struct curl_mem_chunk {
  char *buf;
  size_t size;
};

static size_t write_memory_callback(void *contents, size_t size, size_t nmemb,
                                    void *userp) {
  if (size != 0 && nmemb > SIZE_MAX / size) {
    LOGERR("%s", "Integer overflow in curl write callback");
    return 0;
  }

  size_t realsize = size * nmemb;
  struct curl_mem_chunk *mem = (struct curl_mem_chunk *)userp;

  if (realsize > HEMS_HTTP_MAX_BODY_SIZE ||
      mem->size > HEMS_HTTP_MAX_BODY_SIZE - realsize) {
    LOGERR("HTTP response exceeded maximum allowed size (%u bytes)",
           (unsigned)HEMS_HTTP_MAX_BODY_SIZE);
    return 0;
  }

  char *ptr = realloc(mem->buf, mem->size + realsize + 1);
  if (!ptr) {
    LOGERR("%s", "Out of memory in curl callback (realloc returned NULL)");
    return 0;
  }

  mem->buf = ptr;
  memcpy(&(mem->buf[mem->size]), contents, realsize);
  mem->size += realsize;
  mem->buf[mem->size] = '\0';

  return realsize;
}

static struct curl_slist *build_headers(const char *auth_token,
                                        const char *content_type) {
  struct curl_slist *list = NULL;

  if (auth_token && auth_token[0] != '\0') {
    if (strpbrk(auth_token, "\r\n") != NULL) {
      LOGERR("%s", "Rejected auth token containing CR/LF control characters");
    } else {
      const char *prefix = (strncmp(auth_token, "Bearer ", 7) == 0 ||
                            strncmp(auth_token, "bearer ", 7) == 0)
                               ? "Authorization: "
                               : "Authorization: Token ";
      size_t hdr_len = strlen(prefix) + strlen(auth_token) + 1;
      char *hdr = malloc(hdr_len);
      if (hdr) {
        snprintf(hdr, hdr_len, "%s%s", prefix, auth_token);
        list = curl_slist_append(list, hdr);
        free(hdr);
      }
    }
  }

  const char *ctype = (content_type && content_type[0] != '\0')
                          ? content_type
                          : HEMS_CTYPE_TEXT;
  list = curl_slist_append(list, ctype);
  list = curl_slist_append(list, "Accept: application/json");
  return list;
}

int hems_http_get(const char *url, const char *auth_token, long timeout_sec,
                  bool tls_verify, char **out_response) {
  if (!url || !out_response) {
    return -1;
  }
  *out_response = NULL;

  CURL *handle = curl_easy_init();
  if (!handle) {
    return -1;
  }

  struct curl_mem_chunk chunk = {.buf = malloc(1), .size = 0};
  if (!chunk.buf) {
    curl_easy_cleanup(handle);
    return -1;
  }
  chunk.buf[0] = '\0';

  struct curl_slist *headers = build_headers(auth_token, HEMS_CTYPE_TEXT);

  curl_easy_setopt(handle, CURLOPT_URL, url);
  curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, write_memory_callback);
  curl_easy_setopt(handle, CURLOPT_WRITEDATA, (void *)&chunk);
  curl_easy_setopt(handle, CURLOPT_USERAGENT, HEMS_HTTP_USER_AGENT);
  curl_easy_setopt(handle, CURLOPT_TIMEOUT, timeout_sec);
  curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(handle, CURLOPT_SSL_VERIFYPEER, tls_verify ? 1L : 0L);
  curl_easy_setopt(handle, CURLOPT_SSL_VERIFYHOST, tls_verify ? 2L : 0L);

  CURLcode res = curl_easy_perform(handle);
  long http_code = 0;
  curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &http_code);

  int ret = -1;
  if (res == CURLE_OK && http_code >= 200 && http_code < 300) {
    *out_response = chunk.buf;
    ret = (chunk.size <= (size_t)INT_MAX) ? (int)chunk.size : INT_MAX;
  } else {
    LOGERR("HTTP GET request to '%s' failed: %s (HTTP code: %ld)", url,
           curl_easy_strerror(res), http_code);
    free(chunk.buf);
  }

  curl_slist_free_all(headers);
  curl_easy_cleanup(handle);
  return ret;
}

int hems_http_post(const char *url, const char *auth_token,
                   const char *content_type, const char *body, long timeout_sec,
                   bool tls_verify, char **out_response) {
  if (!url || !out_response) {
    return -1;
  }
  *out_response = NULL;

  CURL *handle = curl_easy_init();
  if (!handle) {
    return -1;
  }

  struct curl_mem_chunk chunk = {.buf = malloc(1), .size = 0};
  if (!chunk.buf) {
    curl_easy_cleanup(handle);
    return -1;
  }
  chunk.buf[0] = '\0';

  struct curl_slist *headers = build_headers(auth_token, content_type);

  curl_easy_setopt(handle, CURLOPT_URL, url);
  curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, write_memory_callback);
  curl_easy_setopt(handle, CURLOPT_WRITEDATA, (void *)&chunk);
  curl_easy_setopt(handle, CURLOPT_USERAGENT, HEMS_HTTP_USER_AGENT);
  curl_easy_setopt(handle, CURLOPT_TIMEOUT, timeout_sec);
  curl_easy_setopt(handle, CURLOPT_POSTFIELDS, body ? body : "");
  curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE,
                   body ? (long)strlen(body) : 0L);
  curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(handle, CURLOPT_SSL_VERIFYPEER, tls_verify ? 1L : 0L);
  curl_easy_setopt(handle, CURLOPT_SSL_VERIFYHOST, tls_verify ? 2L : 0L);

  CURLcode res = curl_easy_perform(handle);
  long http_code = 0;
  curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &http_code);

  int ret = -1;
  if (res == CURLE_OK && http_code >= 200 && http_code < 300) {
    *out_response = chunk.buf;
    ret = (chunk.size <= (size_t)INT_MAX) ? (int)chunk.size : INT_MAX;
  } else {
    LOGERR("HTTP POST request to '%s' failed: %s (HTTP code: %ld)", url,
           curl_easy_strerror(res), http_code);
    free(chunk.buf);
  }

  curl_slist_free_all(headers);
  curl_easy_cleanup(handle);
  return ret;
}
