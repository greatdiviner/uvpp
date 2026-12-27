// uvpp integrations module umbrella header (optional layer, UVPP_INTEGRATIONS).
//
// This module is NOT included by <uvpp/uvpp.h>: UVPP_INTEGRATIONS is OFF by
// default so a consumer that only wants the core library never links the
// external-service adapters. Include the individual headers you use:
//
//   <uvpp/integrations/pb.h>                protobuf wire encoder (write-only)
//   <uvpp/integrations/snappy.h>            Snappy block encoder (literal-only)
//   <uvpp/integrations/json_scan.h>         read-only JSON value locator
//   <uvpp/integrations/sigv4.h>             AWS SigV4 signing + presign
//
// S3 / Elasticsearch / Consul / Prometheus clients live under this directory
// as well and are added when their batches land.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/integrations/json_scan.h>
#include <uvpp/integrations/pb.h>
#include <uvpp/integrations/sigv4.h>
#include <uvpp/integrations/snappy.h>
