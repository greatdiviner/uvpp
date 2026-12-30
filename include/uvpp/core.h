// uvpp core module umbrella header.
// Include this to get the whole module, or include a specific header under
// <uvpp/core/...> for a smaller dependency footprint.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/async.h>
#include <uvpp/core/buffer.h>
#include <uvpp/core/cache.h>
#include <uvpp/core/cancel.h>
#include <uvpp/core/clock.h>
#include <uvpp/core/codec.h>
#include <uvpp/core/combinators.h>
#include <uvpp/core/config.h>
#include <uvpp/core/context.h>
#include <uvpp/core/coro_io.h>
#include <uvpp/core/error.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/core/go.h>
#include <uvpp/core/handle.h>
#include <uvpp/core/hash.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/loop_pool.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/mock_stream.h>
#include <uvpp/core/phases.h>
#include <uvpp/core/poll.h>
#include <uvpp/core/result.h>
#include <uvpp/core/select.h>
#include <uvpp/core/signal.h>
#include <uvpp/core/stall.h>
#include <uvpp/core/store.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/core/timer.h>
#include <uvpp/core/tlv.h>
#include <uvpp/core/util.h>
#include <uvpp/core/util/codec.h>
#include <uvpp/core/work.h>
