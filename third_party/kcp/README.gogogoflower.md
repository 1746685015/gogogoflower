# KCP dependency record

- Upstream: `https://github.com/skywind3000/kcp`
- Pinned commit: `b1a7a2101dcbb96017681a500d6b82bbe5a88766`
- Commit timestamp observed from the upstream Atom feed: `2026-06-23T06:21:10Z`
- License: MIT; the upstream `LICENSE` file is vendored beside the source.
- Integration: source build only; no prebuilt binary is accepted.
- Project boundary: only `common-win32/src/kcp_adapter.cpp` may include `ikcp.h`.

Upstream SHA-256 values:

| File | Upstream SHA-256 |
|---|---|
| `ikcp.c` | `8654038a70d1bbe605aa94f066554ffb30bf28580a58769970221de3ba5027f0` |
| `ikcp.h` | `d67a0e67ba5701f1e882894b4415c4d3ad3d7d9f7231dd2ca68c6037c5217933` |
| `LICENSE` | `6587fd02a924b97dbd6758b0573ddec056fb494a84f3709c5aaa33ce1f7f029c` |

The vendored text uses repository-normalized LF endings, so its byte hashes differ
from the upstream CRLF files. The content is otherwise unmodified. Vendored LF
SHA-256 values:

| File | Vendored SHA-256 |
|---|---|
| `ikcp.c` | `8521045d0e552bf9b768cafadbf104bc170eccfc8f562c82166844a694745437` |
| `ikcp.h` | `2b4094cb65ab41bd59a375baa1d05615abe720277aa016668df12b9c759731d2` |
| `LICENSE` | `abcb12583b5ffa9ffbd1fd5bfeaeea4c3f7f7a81313f39b772e9525db2f0c26e` |

When updating this dependency, review the upstream diff, update both hash tables,
run the x86/x64 adapter tests, and record the change independently from feature
work.
