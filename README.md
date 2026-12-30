# SQLite — pinned amalgamation snapshot

SQLite is uvpp's default persistent metadata engine (`UVPP_PLUGIN_STORE_SQLITE=ON`,
`uvpp::store::Backend::kSqlite`) and the storage behind the PCDN block cache.

## Why a snapshot repository instead of the upstream repository

Upstream `https://github.com/sqlite/sqlite` ships no CMake build and does not
commit the generated amalgamation; producing `sqlite3.c` from a checkout needs
a `configure` run and Tcl tooling at build time, which does not fit CMake's
`add_subdirectory` model or cross-compilation. The official single-file
amalgamation is the supported distribution form, so this repository pins that
snapshot; uvpp consumes it as the `third_party/sqlite3` submodule from the
`deps/sqlite3` branch of `greatdiviner/uvpp`.

| | |
|---|---|
| Upstream | <https://github.com/sqlite/sqlite> |
| Version | 3.55.0, tag `version-3.55.0`, commit `65ceee7c97b1ec3db2c2e76a78f3c254abc1d473` |
| Generated | 2026-12-29 via `./configure && make sqlite3.c` in a clean checkout |
| License | Public domain (SQLite) |
| Files | `sqlite3.c`, `sqlite3.h`, `sqlite3ext.h` |

SHA-256:

```
d16663a4682aed21b2e595c68d94758b94c1efba655636093cf18f12b4c1df5a  sqlite3.c
40f64c4288bb9ec835d5f8926bfcbb610e715af625d4041a4d82beaaa3945ed6  sqlite3.h
48963abfefb41ac329ef9d706acb5eadba952a99a748285c9ded6b5e0942721b  sqlite3ext.h
```

## How uvpp uses it

CMake compiles `sqlite3.c` straight into `uvpp` with warnings suppressed (`-w`
/ `/W0`) when `UVPP_PLUGIN_STORE_SQLITE=ON`; all access goes through the
internal `uvpp::sql::Connection` / `uvpp::sql::Statement` wrapper
(`src/core/detail/sql_backend.h`).  Mutually exclusive with
`UVPP_PLUGIN_STORE_SQLCIPHER`.

## Updating

1. Check out the target `version-*` tag.
2. Run `./configure && make sqlite3.c`.
3. Copy `sqlite3.c`, `sqlite3.h`, `sqlite3ext.h` here and refresh the hashes above.
4. `./uvpp_tests store` and `./uvpp_tests node_block` (with
   `-DUVPP_PLUGIN_STORE_SQLITE=ON -DUVPP_PCDN_NODE_CACHE=ON`).