// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// Umbrella header.

#include <uvpp/async.h>
#include <uvpp/error.h>
#include <uvpp/handle.h>
#include <uvpp/loop.h>
#include <uvpp/loop_thread.h>
#include <uvpp/phases.h>
#include <uvpp/poll.h>
#include <uvpp/resolve.h>
#include <uvpp/signal.h>
#include <uvpp/timer.h>
#include <uvpp/work.h>

#define UVPP_VERSION_MAJOR 1
#define UVPP_VERSION_MINOR 1
#define UVPP_VERSION_PATCH 0
#define UVPP_VERSION_STRING "1.1.0"
