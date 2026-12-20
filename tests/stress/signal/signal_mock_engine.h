/*
 * Shared strong mock engine state for the signal stress fixtures.
 *
 * The production bridge loads libweft-engine.so from the executable's $ORIGIN.
 * signal_mock_engine.c is compiled into a temporary libweft-engine.so beside a
 * copy of the test binary (see signal_mock_harness.h). This header exposes the
 * mock state layout for the re-executed test, which binds the control symbols
 * from the loaded shared object.
 */
#ifndef WEFT_STRESS_SIGNAL_MOCK_ENGINE_H
#define WEFT_STRESS_SIGNAL_MOCK_ENGINE_H

#include "weft_engine.h"

#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct mock_signal_engine_state {
    volatile int alive;
    volatile int active_handlers;
    volatile int wait_in_handler;
    volatile int handler_entered;
    volatile int handler_release;
    int handler_rc;
    int init_calls;
} mock_signal_engine_state;

#endif /* WEFT_STRESS_SIGNAL_MOCK_ENGINE_H */
