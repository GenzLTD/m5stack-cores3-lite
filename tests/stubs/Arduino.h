// Minimal Arduino shim for host-side unit tests of the device-link protocol.
//
// The files under src/link/ that are exercised by the host tests only touch
// a very small slice of the Arduino API: fixed-width integer types, size_t,
// snprintf() and the global millis(). This shim provides exactly that slice
// and nothing else — it never emulates hardware.
//
// LinkSession::parseHello() is the only place that calls the global millis()
// instead of taking a timestamp argument, so the tests drive it through
// g_test_millis.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

extern uint32_t g_test_millis;

inline uint32_t millis() { return g_test_millis; }
