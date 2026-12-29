// uvpp - shared Protobuf control-plane umbrella (uvpp::proto).
//
// One schema tree (proto/uvpp/v1) + one codec layer for every PCDN backend
// service and the signaling control plane. Built only when UVPP_PROTOBUF=ON.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/v1/common.pb.h>
#include <uvpp/v1/envelope.pb.h>

#include <uvpp/proto/envelope.h>
#include <uvpp/proto/registry.h>