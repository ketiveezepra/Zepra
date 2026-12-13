# ASan/UBSan sweep, 2026-12-13 (plan Step 1.2)

**Build:** `build_asan`, Debug, with `-fsanitize=address,undefined -fno-omit-frame-pointer -O1`.

**Code:** `main` at `2d147ced` plus #122 (image loads across rebuilds) and #123 (host objects taken for Proxy). Those two are the crashes that earlier steps had already found.

**Sweep settings:** `tools/beta-sweep/run.sh --runs 1 --wait 60 --capture-ms 40000`, run under `ASAN_OPTIONS=detect_leaks=0` and `UBSAN_OPTIONS=print_stacktrace=1`.

## Result

All 25 sites load without an ASan report. Every report found became a fix PR:

| Finding | Where | Fix |
| --- | --- | --- |
| UBSan: `memcpy` with a null pointer and 0 bytes | `TypedArray.prototype.slice` and `new XArray(emptyTypedArray)`, `typed_array.cpp:578` and `:402` | #125 |
| SIGSEGV at exit: OpenSSL's `atexit` cleanup under the update check's first TLS setup | `SSLContext::initialize`, NXNet | #126 + KetiveeAI/NXNet#7 |
| (before the sweep) SIGSEGV under jemalloc: `element.dataset` taken for a Proxy | `Object::keys` | #123 |

Notes:

- **Gmail and X in the first pass:** the X display briefly refused connections, so Gmail didn't start and X hit the exit-time TLS crash above. Rerun 2 of 2 each with a working display: no reports.
- **Clean quit found by Step 1.3:** `~CSSEngine` crashed with a double free (globals torn down out of order). Fixed in #124.
- **Leak detection was off:** every JS object leaks until Step 1.4, so leak reports would be noise for now.
