// SPDX-License-Identifier: CC0-1.0
#pragma once
#include <stdio.h>
extern int g_shim_trace;
#define SHIM_TR(lvl, ...) do { if (g_shim_trace) { fprintf(stderr, "[mbed %s] ", lvl); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define tr_info(...)  SHIM_TR("info", __VA_ARGS__)
#define tr_debug(...) SHIM_TR("dbg ", __VA_ARGS__)
#define tr_err(...)   SHIM_TR("err ", __VA_ARGS__)
#define tr_error(...) SHIM_TR("err ", __VA_ARGS__)
#define tr_warn(...)  SHIM_TR("warn", __VA_ARGS__)
