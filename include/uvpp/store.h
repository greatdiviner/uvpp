// uvpp store module umbrella header.
// Include this to mark the module; the optional store clients are plugins and
// are pulled in explicitly from their own headers:
//
//   <uvpp/store/redis/redis_resp.h>      RESP2 codec (header-only, no I/O)
//   <uvpp/store/redis/redis_error.h>     RedisError / ErrorKind / Classify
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