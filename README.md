# SQLCipher — pinned amalgamation snapshot

SQLCipher is uvpp's encrypted metadata engine (`UVPP_PLUGIN_STORE_SQLCIPHER=ON`,
`uvpp::store::Backend::kSqlCipher`).  It exposes the same `sqlite3_*` C API as
SQLite and adds page-level encryption (AES-256-CBC + HMAC-SHA512 by default)
through OpenSSL's libcrypto.

## Why an amalgamation instead of a submodule

Upstream `https://github.com/sqlcipher/sqlcipher` has no CMake build (autosetup
only) and does not commit the generated amalgamation, so a submodule could not
be compiled with `add_subdirectory`.  The single-file amalgamation generated
from the v4.22.0 tag is vendored instead:

| | |
|---|---|
| Upstream | <https://github.com/sqlcipher/sqlcipher> |
| Version | v4.22.0, commit `9c847bda1c2a24f1fdec634399529253163766fc` |
| Generated | 2026-12-29 via `./configure --with-tempstore=yes CFLAGS="-DSQLITE_HAS_CODEC" LDFLAGS="-lcrypto" && make sqlite3.c` |
| License | BSD-style (see `LICENSE.txt` / `LICENSE.md`); SQLite public-domain parts in `SQLITE_LICENSE.md` |
| Files | `sqlite3.c`, `sqlite3.h`, `sqlite3ext.h` |

SHA-256:

```
0f8237c71c862d8d57fbc93cfda5e275d19b5f40730b01290737cd86a133d319  sqlite3.c
7112a45d5602ab2c4e2905b4ca64999fbc27a878a86b46d19251d078ad36eee6  sqlite3.h
48963abfefb41ac329ef9d706acb5eadba952a99a748285c9ded6b5e0942721b  sqlite3ext.h
```

## How uvpp uses it

CMake compiles `sqlite3.c` straight into `uvpp` with warnings suppressed,
defines `SQLITE_HAS_CODEC=1`, `SQLITE_TEMP_STORE=2`,
`SQLITE_EXTRA_INIT=sqlcipher_extra_init` and
`SQLITE_EXTRA_SHUTDOWN=sqlcipher_extra_shutdown` (required by SQLCipher 4.22), and
links OpenSSL `Crypto`.  All access goes through the internal `uvpp::sql::Connection` /
`uvpp::sql::Statement` wrapper (`src/core/detail/sql_backend.h`).  Mutually
exclusive with `UVPP_PLUGIN_STORE_SQLITE` (both define `sqlite3_*` symbols).

## Updating

1. Check out the target `vX.Y.Z` tag.
2. Run `./configure --with-tempstore=yes CFLAGS="-DSQLITE_HAS_CODEC" LDFLAGS="-lcrypto" && make sqlite3.c`.
3. Copy `sqlite3.c`, `sqlite3.h`, `sqlite3ext.h` here, refresh the hashes above,
   and refresh `LICENSE.txt` / `LICENSE.md` if upstream changed them.
4. Build with `-DUVPP_PLUGIN_STORE_SQLCIPHER=ON` and check Open/read/write with a
   key plus wrong-key rejection (`UV_EACCES`).