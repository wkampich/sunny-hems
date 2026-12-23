/*
 * MIT License
 *
 * Copyright (c) 2026 Wolfgang Kampichler
 */

/**
 * @author  Wolfgang Kampichler
 * @date    2026-11-11
 *
 * @file    log.h
 * @brief   ISO 8601 timestamp formatting and structured logging macros.
 */

#ifndef LOG_H_INCLUDED
#define LOG_H_INCLUDED

#include <stdio.h>
#include <string.h>

#define DO_DEBUG 1

extern int log_setdebug; /* set from environment at runtime */
extern int log_settime;  /* set from environment at runtime */

char *log_time(void);

#define __SHORT_FILE__                                                         \
  (strrchr(__FILE__, '/')                                                      \
       ? strrchr(__FILE__, '/') + 1                                            \
       : (strrchr(__FILE__, '\\') ? strrchr(__FILE__, '\\') + 1 : __FILE__))

#define __LOG__(filename, format, loglevel, ...)                               \
  do {                                                                         \
    if (log_settime == 1) {                                                    \
      fprintf(filename, "%s %-5s [%s] [%s:%d] " format "\n", log_time(),       \
              loglevel, __func__, __SHORT_FILE__, __LINE__, ##__VA_ARGS__);    \
    } else {                                                                   \
      fprintf(filename, "%-5s [%s] [%s:%d] " format "\n", loglevel, __func__,  \
              __SHORT_FILE__, __LINE__, ##__VA_ARGS__);                        \
    }                                                                          \
    fflush(filename);                                                          \
  } while (0)

#ifdef DO_DEBUG
#define LOGDBG(format, ...)                                                    \
  do {                                                                         \
    if (log_setdebug == 1) {                                                   \
      __LOG__(stdout, format, "DEBUG", ##__VA_ARGS__);                         \
    }                                                                          \
  } while (0)
#else
#define LOGDBG(format, ...)                                                    \
  do {                                                                         \
    if (0) {                                                                   \
      __LOG__(stdout, format, "DEBUG", ##__VA_ARGS__);                         \
    }                                                                          \
  } while (0)
#endif

#define LOGWRN(format, ...) __LOG__(stdout, format, "WARN", ##__VA_ARGS__)
#define LOGERR(format, ...) __LOG__(stderr, format, "ERROR", ##__VA_ARGS__)
#define LOGINF(format, ...) __LOG__(stdout, format, "INFO", ##__VA_ARGS__)

#endif /* LOG_H_INCLUDED */
