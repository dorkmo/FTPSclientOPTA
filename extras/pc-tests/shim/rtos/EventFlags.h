// SPDX-License-Identifier: CC0-1.0
// PC stand-in for rtos::EventFlags. One thread only: a wait runs the socket
// event pump (shim_pump) until one of the wanted flags is set or time is up.
#pragma once
#include <stdint.h>
#ifndef osFlagsError
#define osFlagsError          0x80000000U
#define osFlagsErrorTimeout   0xFFFFFFFEU
#define osWaitForever         0xFFFFFFFFU
#endif
namespace rtos {
class EventFlags {
public:
    EventFlags() : _flags(0) {}
    explicit EventFlags(const char *) : _flags(0) {}
    uint32_t set(uint32_t flags) { _flags |= flags; return _flags; }
    uint32_t clear(uint32_t flags = 0x7fffffff) { uint32_t old = _flags; _flags &= ~flags; return old; }
    uint32_t get() const { return _flags; }
    uint32_t wait_any(uint32_t flags = 0, uint32_t millisec = osWaitForever, bool clear = true);
private:
    uint32_t _flags;
};
}
