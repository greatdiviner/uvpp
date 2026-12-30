// uvpp integrations module umbrella header (optional layer, UVPP_INTEGRATIONS).
//
// SPDX-License-Identifier: MIT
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
//   <uvpp/integrations/http_error.h>        HttpError / Reply<T> (non-2xx as a value)
//   <uvpp/integrations/s3_client.h>         S3 objects (SigV4), needs UVPP_HAS_DNS
//   <uvpp/integrations/es_client.h>         Elasticsearch index/bulk/search
//   <uvpp/integrations/consul_client.h>     Consul KV (?raw) + health
//   <uvpp/integrations/prom_remote_write.h>  Prometheus remote-write (protobuf + snappy)
//
// The service clients need `web::Client`, so they only exist when the build has
// DNS (`UVPP_HAS_DNS`); the umbrella header includes them under that guard.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/integrations/http_error.h>
#include <uvpp/integrations/json_scan.h>
#include <uvpp/integrations/pb.h>
#include <uvpp/integrations/sigv4.h>
#include <uvpp/integrations/snappy.h>

#if defined(UVPP_HAS_DNS)
#include <uvpp/integrations/consul_client.h>
#include <uvpp/integrations/es_client.h>
#include <uvpp/integrations/prom_remote_write.h>
#include <uvpp/integrations/s3_client.h>
#endif
