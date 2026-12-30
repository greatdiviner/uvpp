# ikcp — pinned KCP fork (uvpp submodule)

KCP is a reliable ARQ protocol over UDP: it trades bandwidth for latency, which
is why it is the transport of choice for signalling, node control and other
small-packet links where a TCP handshake or a head-of-line stall costs more than
the retransmissions do.

uvpp wraps it rather than re-implementing it. Upstream is a single 2000-line C
file with no build system of its own. uvpp pins its patched fork (64-bit conv,
29-byte header) as the `third_party/kcp` submodule from the `deps/kcp` branch
of `greatdiviner/uvpp`; this repository is the pinned source snapshot.

## Provenance

| | |
|---|---|
| Upstream | <https://github.com/skywind3000/kcp> (`master`) |
| Files | `ikcp.c`, `ikcp.h`, `LICENSE` |
| Fetched | 2026-12-22 |
| License | MIT, Copyright (c) 2017 Lin Wei (skywind3000 at gmail.com) |

Upstream hashes, for anyone re-checking the pull:

```
8654038a70d1bbe605aa94f066554ffb30bf28580a58769970221de3ba5027f0  ikcp.c   (pristine)
d67a0e67ba5701f1e882894b4415c4d3ad3d7d9f7231dd2ca68c6037c5217933  ikcp.h   (pristine, CRLF)
```

After patch 0001 the files in this directory hash to:

```
6e96271911d084ff79b962efef076aa6ea74c83cfc64dffebcf9f94d23176b20  ikcp.c   (patched)
a8b1613daa4a452bf22d25af1cc3dd7e558937e212e7a70761a1ccf5ea6c6ef5  ikcp.h   (upstream content, LF endings)
```

`LICENSE` is byte-identical to upstream; `ikcp.c` carries patch 0001; `ikcp.h` is
upstream's content with its 452 CRLF endings normalized to LF. Why normalize: the
file is a text file as far as git is concerned, and `git am` strips a trailing CR
from every patch line unless it is given `--keep-cr`, so a CRLF copy in the repo
would silently diverge from what a receiver gets by applying the patch. With LF
here, `git am` reproduces these bytes exactly on every platform.

`.gitattributes` marks `third_party/**` as `-text` on top of that, so no checkout
converts anything either - without it, the repo-wide `eol=lf` rule would be the
only thing standing between a Windows clone and a rewritten file.

## Patch 0001 — the wire codec is uvpp's

`ikcp_encode16u/decode16u/encode32u/decode32u` are the only four functions that
touch the KCP header layout. Upstream implements them two ways and picks with
`IWORDS_BIG_ENDIAN || IWORDS_MUST_ALIGN`:

```c
*(IUINT32*)p = l;            /* UB on misaligned storage */
```

and

```c
for (i = 0; i < 4; i++) *p++ = (char)(l >> (8 * i));
```

The cast form is undefined behaviour whenever the storage is not 4-byte aligned,
and the guard is a compile-time guess about the CPU rather than a property of the
pointer. Both forms are avoided here: the four functions now call
`uvpp_store_le16/load_le16/store_le32/load_le32` from `<uvpp/core/detail/endian.h>`,
which are `memcpy`-based and state little-endianness explicitly.

Consequences, all of them wanted:

* No alignment or aliasing UB, on every one of uvpp's targets (x86_64 and
  aarch64, Windows/macOS/Linux/Android/iOS).
* The KCP header layout is written down in exactly one place in the codebase
  (`detail/endian.h`), next to the other wire formats uvpp speaks.
* The wire format is **unchanged**: same 24-byte header, same field order, same
  little-endian encoding. A uvpp peer interoperates with stock `ikcp` and with
  `kcptun`.

`ikcp.c` is compiled with warnings suppressed (`-w` / `/W0`) because it is
third-party C that does not survive `-Wall -Wextra -Wpedantic`. That suppression
applies to the file only; uvpp's own code keeps the strict flags.

## Updating

1. Re-pull `ikcp.c`/`ikcp.h`/`LICENSE` from upstream `master`.
2. Re-apply patch 0001 to the four codec functions in `ikcp.c` (the block is
   marked with a `uvpp patch 0001` comment, so a diff against upstream shows it).
3. Update the hashes and the fetch date in this file.
4. `./build/uvpp_tests kcp` — `test_kcp.cc` runs real ARQ over a simulated lossy
   link, so a regression in the codec shows up as failed delivery, not as a
   silent byte swap.
