// SPDX-License-Identifier: CC0-1.0
#pragma once
#include <stdio.h>
#include <stdlib.h>
#define MBED_MAKE_ERROR(module, code) (-1)
#define MBED_ERROR(status, msg) do { fprintf(stderr, "MBED_ERROR: %s\n", msg); abort(); } while (0)
#define MBED_MODULE_NETWORK_STACK 0
#define MBED_ERROR_CODE_OUT_OF_MEMORY 0
