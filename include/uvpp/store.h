// uvpp store module umbrella header.
//
// SPDX-License-Identifier: MIT
// Include this to mark the module; the optional store clients are plugins and
// are pulled in explicitly from their own headers:
//
//   <uvpp/store/redis/redis_resp.h>      RESP2 codec (header-only, no I/O)
//   <uvpp/store/redis/redis_error.h>     RedisError / ErrorKind / Classify
//
//   <uvpp/store/postgres/pg_client.h>    Client / ClientOptions / ConnectionOptions
//   <uvpp/store/postgres/pg_pool.h>      Pool / Lease / Transaction / PoolOptions
//   <uvpp/store/postgres/pg_result.h>    Value / ResultSet / QueryResult
//   <uvpp/store/postgres/pg_param.h>     Param / Query
//   <uvpp/store/postgres/pg_error.h>     SqlError / ErrorKind / Classify
//   <uvpp/store/postgres/pg_timeout.h>   Timeout (header-only, CancelSource + Timer)
//
// Not to be confused with the metadata key/value store in <uvpp/core/store.h>
// (store::MetadataStore / OpenStore / Memory / SQLite): that one is a core
// abstraction, whereas this module hosts optional database *client* plugins.
//
// This header deliberately includes nothing: UVPP_REDIS / UVPP_POSTGRES are OFF
// by default, and an umbrella that pulled the plugin headers in would break that
// boundary the moment a consumer only wants the core library.
//
// SPDX-License-Identifier: MIT

#pragma once