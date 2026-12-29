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
  through `FetchContent` (`-DUVPP_LIBUV_PROVIDER=fetch`), and
  `-DUVPP_LIBUV_PROVIDER=system` uses an installed libuv.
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

## QUIC data-plane backends (`third_party/picotls`, `third_party/picoquic`, `third_party/ngtcp2`)

- picotls: https://github.com/h2o/picotls (MIT)
- picoquic: https://github.com/private-octopus/picoquic (MIT)
- ngtcp2: https://github.com/ngtcp2/ngtcp2 (MIT)
- All three are git submodules pinned to fixed commits and are only used when
  `UVPP_PICOQUIC` or `UVPP_NGTCP2` is enabled (both default OFF). They run TLS
  through picotls on the same OpenSSL 3 that `UVPP_TLS` links; no second TLS
  library is involved.

## zlib-ng (`third_party/zlib-ng`)

- Upstream: https://github.com/zlib-ng/zlib-ng
- License: zlib license (see `third_party/zlib-ng/LICENSE.md`)
- How it arrives: as the git submodule `third_party/zlib-ng` (pinned to 2.3.3),
  compiled in tree in zlib-compatible mode (`ZLIB_COMPAT=ON`) when
  `UVPP_FILTER_ZLIB=ON`.  `UVPP_ZLIB_PROVIDER=system` falls back to a system
  zlib; `UVPP_ZLIB_PREFIX=<prefix>` still overrides with an explicit prefix.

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
