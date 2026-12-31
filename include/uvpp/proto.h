// uvpp - shared Protobuf control-plane umbrella (uvpp::proto).
//
// One schema tree (proto/uvpp/v1) + one codec layer for every PCDN backend
// service and the signaling control plane. Built only when UVPP_PROTOBUF=ON:
// with the switch off the generated `uvpp/v1/*.pb.h` headers do not exist, so
// this umbrella is empty rather than "declared but unusable".
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/features.h>

#if UVPP_HAS_PROTOBUF

#include <uvpp/v1/common.pb.h>
#include <uvpp/v1/envelope.pb.h>

#include <uvpp/proto/envelope.h>
#include <uvpp/proto/registry.h>

#endif  // UVPP_HAS_PROTOBUF
