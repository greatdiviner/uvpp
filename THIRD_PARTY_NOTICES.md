# Third-party notices

uvpp itself is MIT licensed (see `LICENSE`). It depends on the following
third-party components at build or run time.

## libuv

- Upstream: https://github.com/libuv/libuv
- License: MIT (libuv is distributed under the same MIT text as `LICENSE`,
  with copyright held by the libuv contributors)
- How it arrives: as the git submodule `third_party/libuv` (pinned to
  v1.53.0), built in tree by default. If the submodule is not checked out,
  `CMakeLists.txt` falls back to fetching the tag pinned in `UVPP_LIBUV_TAG`
  pinned as the `third_party/libuv` submodule and built in tree by its own
  CMake build. `UVPP_LIBUV_PROVIDER` accepts only `vendored`: `fetch` (network
  at build time) and `system` (an installed libuv) are rejected at configure.
- Because libuv is linked into the same binary as uvpp, any distributed
  artifact that contains uvpp also contains libuv. Ship libuv's MIT notice with
  it; if you build statically, the notice is the only obligation.

## Apple system frameworks

`Resolver` on iOS and macOS uses CFNetwork and CoreFoundation through
`src/resolve_apple.cc`. These are part of the operating system; nothing is
redistributed, and they are linked with `find_library(... REQUIRED)`.

## Windows system libraries

`src/resolve_windows.cc` uses `GetAddrInfoExW` from `Ws2_32.lib`, which ships
with Windows. Nothing is redistributed.

## Optional components

- Android builds link the NDK C++ runtime (`c++_static` by default, see
  `cmake/toolchains/android-aarch64.cmake`). The NDK runtime is covered by the
  NDK's own notices, which your app's packaging step already carries.

## Observability components (v3.74)

`transport::ScenarioMetrics`, labelled `metrics::Registry` buckets, `Tap`, `Discovery` and `rpc::` are
implemented in-tree with the C++ standard library and libuv only. They introduce no new third-party
dependency and add no new redistribution obligation beyond libuv and the optional OpenSSL/zlib
components already listed in the build configuration.

## KCP (`third_party/kcp`)

- Upstream: https://github.com/skywind3000/kcp (MIT)
- Vendored in-tree as `third_party/kcp/ikcp.c` / `ikcp.h` (the upstream single-file
  library plus its LICENSE and README) with uvpp's own patches applied, so the
  patched copy is maintained here rather than through a submodule.

## QUIC data-plane backend (`third_party/picotls`, `third_party/ngtcp2`)

- picotls: https://github.com/h2o/picotls (MIT)
- ngtcp2: https://github.com/ngtcp2/ngtcp2 (MIT)
- Both are git submodules pinned to fixed commits and are only used when
  `UVPP_NGTCP2` is enabled (default OFF). ngtcp2 runs TLS through picotls on the
  same OpenSSL 3 that `UVPP_TLS` links; no second TLS library is involved.
- picoquic (https://github.com/private-octopus/picoquic, MIT) was vendored and
  removed at v7.24.11: it lost the QUIC backend evaluation and ngtcp2 is now the
  only QUIC stack in the tree. No picoquic code remains.

## zlib-ng (`third_party/zlib-ng`)

- Upstream: https://github.com/zlib-ng/zlib-ng
- License: zlib license (see `third_party/zlib-ng/LICENSE.md`)
- How it arrives: as the git submodule `third_party/zlib-ng` (pinned to 2.3.3),
  compiled in tree in zlib-compatible mode (`ZLIB_COMPAT=ON`) when
  `UVPP_FILTER_ZLIB=ON`. `UVPP_ZLIB_PROVIDER` accepts only `vendored`; there is
  no fallback to a system zlib.

## SQLite (`third_party/sqlite3`)

- Upstream: https://github.com/sqlite/sqlite
- License: public domain (SQLite)
- How it arrives: vendored amalgamation `sqlite3.c`/`sqlite3.h`/`sqlite3ext.h`
  generated from tag `version-3.55.0` (see `third_party/sqlite3/README.md`),
  compiled only when `UVPP_PLUGIN_STORE_SQLITE=ON`.

## SQLCipher (`third_party/sqlcipher`)

- Upstream: https://github.com/sqlcipher/sqlcipher
- License: BSD-style (see `third_party/sqlcipher/LICENSE.txt`); SQLite parts
  public domain
- How it arrives: vendored amalgamation generated from tag `v4.22.0` (see
  `third_party/sqlcipher/README.md`), compiled only when
  `UVPP_PLUGIN_STORE_SQLCIPHER=ON`, and linked against OpenSSL 3's libcrypto.

## OpenSSL (`third_party/openssl`)

- Upstream: https://github.com/openssl/openssl
- License: Apache-2.0 (see `third_party/openssl/LICENSE.txt`)
- How it arrives: as the git submodule `third_party/openssl` (pinned to tag
  `openssl-3.6.5`). Upstream ships no CMake build, so uvpp maintains one in
  `cmake/third_party/openssl`: `perl Configure` runs only to produce the layout
  table and the generated sources, and every object is then compiled and linked
  by CMake. There is no system OpenSSL path and no `UVPP_OPENSSL_PROVIDER`
  switch any more. Needed by `UVPP_TLS` / `UVPP_DTLS`,
  `UVPP_FILTER_CRYPTO`, the QUIC backends and `UVPP_PLUGIN_STORE_SQLCIPHER`.
- When built in tree it is linked statically into uvpp; ship OpenSSL's
  Apache-2.0 notice with any distributed artifact that contains it.

## PostgreSQL libpq (`third_party/postgresql`)

- Upstream: https://github.com/postgres/postgres
- License: PostgreSQL License (BSD-like, see `third_party/postgresql/COPYRIGHT`)
- How it arrives: as the git submodule `third_party/postgresql` (pinned to tag
  `REL_18_7`), built in tree by default on POSIX hosts with make
  (`UVPP_POSTGRES_PROVIDER=auto`) — its Configure and
  `make -C src/interfaces/libpq` run through ExternalProject, which (as
  upstream documents for Git checkouts) also needs flex and bison.
  `-DUVPP_POSTGRES_PROVIDER=system` uses `find_package(PostgreSQL 14)` instead.
  Only compiled when `UVPP_POSTGRES=ON` (default OFF).
