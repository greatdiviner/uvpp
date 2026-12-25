// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transfer.h
/// @brief 通用分片传输（v3.72）：Range、PieceSource 与并行 PieceFetcher。
///
/// 以 `UVPP_TRANSFER_RANGE` 编译开关控制（默认 ON，PUBLIC 宏
/// `UVPP_HAS_TRANSFER_RANGE`）；关闭时本头不引入任何声明与源码。

#if defined(UVPP_HAS_TRANSFER_RANGE) && UVPP_HAS_TRANSFER_RANGE
#include <uvpp/pcdn/transfer/range.h>
#include <uvpp/pcdn/transfer/piece_source.h>
#endif
