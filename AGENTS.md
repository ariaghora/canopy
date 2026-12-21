# AGENTS.md

Canopy is an ahead-of-time Python-to-C11 compiler written in Odin targeting CPython 3.15 semantics.

## Repository layout

<!-- dowel:claim key=agents-tests-layout kind=derived_fact supports=entity-18506a47bae79804,entity-0fe09c170b5697b0,entity-4037801553eca606 -->
- `src/` — Odin compiler stages (lexer, parser, checker, emitter, module loader, C build driver, runtime unit cache).
- `runtime/` — ISO C11 runtime library (`rt.h`, `rt.c`, split `rt_*.c`/`.inc` units, and native stdlib cores `rt_core_*.c`/`.inc`). Embedded into the `canopy` binary at build time via `#load_directory("../runtime")`.
- `tests/` — Unified strict-C11 differential test harness (`run_tests.py`), standalone portability runner (`portable_native.py`), shared bounded persistent cache (`harness_cache.py`), and test suites (`run/`, `dynamic/`, `multi/`, `warnings/`, `codon_gap/`, `reject/`, `runtime_errors/`).
- `bench/` — Benchmark programs and comparison scripts (`compare.py`).
- `tools/` — Runtime table generators (`gen_attr_names.py`, `gen_codec_tables.py`, `gen_dirnames.py`, `gen_opcode_tables.py`, `gen_unicode_tables.py`, `gen_unicodedata_tables.py`) and resource-limited runner (`run_limited.py`).
- `docs/` — Architecture and compiler contract (`DESIGN.md`) and gap register (`GAPS.md`).

## Build & test

```sh
# Build the compiler (produces ./canopy)
odin build src -out:canopy -vet -strict-style

# Build and install to /usr/local/bin/canopy (use --prefix DIR for a custom prefix)
sh install.sh

# Run targeted differential tests by substring or group
# Groups: run, multi, warnings, dynamic, gap, reject, runtime, smoke, lexer, mypy, limits, portable
python3 tests/run_tests.py -k <substr>
python3 tests/run_tests.py --only run -k <substr>

# Run the full strict-C11 (-O2 + per-TU rt_*.c) differential test suite against python3
# Uses bounded persistent caches by default (<= 512 MiB); pass --no-cache for a cold run
python3 tests/run_tests.py --require-mypy -j 8
python3 tests/run_tests.py --require-mypy --no-cache -j 8

# Standalone portability runner (for alternate C compilers via --cc or cross-platform checks)
python3 tests/portable_native.py -j 8
python3 tests/portable_native.py --cc gcc -k <substr>
```

Because `canopy` embeds `runtime/` at build time, rebuild `canopy` after editing files in `runtime/` (or set `CANOPY_RUNTIME=runtime` while iterating locally).

## Engineering invariants

- **Correctness over coverage:** Every accepted program must match `python3`'s stdout and exit code. Rejecting an unsupported construct with a compile error is always preferable to a silent behavioral difference.
- **CPython 3.15 parity:** Standard-library behavior comes from compiling CPython's own `Lib/` `.py` files alongside native C cores for C-backed modules. Never hand-port `.py` stdlib modules into C.
- **Portable ISO C11:** Both `runtime/` and generated C must compile cleanly under `-std=c11 -pedantic-errors -Wall -Wextra -Werror` with no GCC or Clang extensions.
- **Modular runtime:** Keep native stdlib cores in isolated runtime translation units (`runtime/rt_core_*.c`/`.inc`, registered in `src/cache.odin`) so programs that do not import them pay zero binary-size cost.

## Verification & docs hygiene

- **Verify against the current build:** Back every pass/fail result, count, or benchmark claim with a check run on the exact binary or revision being reported, citing the command and observed output.
- **No unverified carry-over:** Re-run checks instead of repeating figures from docs, memory, or earlier runs. Show behavioral comparisons as expected vs. observed side by side using real captured output.
- **Scope checks honestly:** Run every applicable check available in the environment. Label an item "not checked" only when it genuinely cannot run locally (e.g., Linux-only checks on macOS or `sudo`-gated installs), and state why.
- **Keep `docs/GAPS.md` current:** Update `docs/GAPS.md` in the same change whenever a gap is discovered, introduced, or closed. Keep silent behavioral differences (compiles cleanly but differs from `python3`) listed first.
- **Mark open choices explicitly:** Record unapproved design choices and gap entries as open rather than decided or accepted unless explicitly decided by the maintainer.