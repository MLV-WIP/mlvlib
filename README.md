# mlvlib

Header-only C++20+ utilities library — general helpers and primitives shared
across MLV projects (starting with [slab-pool-allocator](https://github.com/MLV-WIP/slab-pool-allocator)).

## Contents

| Header | Namespace | Description |
|--------|-----------|-------------|
| `mlvlib/version.hpp` | `mlvlib` | Last-released SemVer macros (`MLVLIB_VERSION_*`); updated by semantic-release |
| `mlvlib/helper.hpp` | `mlvlib` | Debug flags, `print`/`println` shims, `runtime_assert`, KiB/MiB/GiB literals, cache-line helpers |
| `mlvlib/lock_traits.hpp` | `mlvlib` | Lock concepts (`BasicLockable`, `Lockable`), `lock_traits<Lock>`, `assert_lock_held()` |
| `mlvlib/spinlock.hpp` | `mlvlib` | Hybrid TTAS + pause/yield + 3-state native futex lock (`Lockable`) |
| `mlvlib/null_lock.hpp` | `mlvlib` | No-op lock for single-threaded builds (empty in release, debug owner checks) |
| `mlvlib/lifetimeobserver.hpp` | `mlvlib` | Intrusive weak liveness tracking for async callbacks |
| `mlvlib/mlvlib.hpp` | — | Umbrella include |

## Layout

```
mlvlib/                 # public headers (#include "mlvlib/...")
demos/                  # example programs
docs/                   # API and implementation guides
docs/deepdive/          # longer design write-ups (SpinLock analysis)
test/                   # Google Test suite
```

## Quick start

```bash
./configure --enable-tests --enable-demo
make
make test
make demo
```

**Build types** (same model as slab-pool-allocator):

```bash
make BUILD_TYPE=debug
make BUILD_TYPE=release     # optimized (-O3 -DNDEBUG); coverage off by default
make BUILD_TYPE=coverage    # debug flags + gcov into obj/coverage (isolated)
make BUILD_TYPE=addrsan     # default (ASan + UBSan; + LSan on Linux)
make BUILD_TYPE=threadsan
make coverage               # → obj/coverage; runs tester + demo_tidy_surface; merges report
```

`make coverage` builds a dedicated **`obj/coverage`** tree (same debug codegen as
`BUILD_TYPE=debug`, plus gcov — does not touch `obj/release` or `obj/debug`),
runs **tester** and **demo_tidy_surface**, then merges their gcov data into one
`mlvlib/` line summary (`ci/merge-gcov.py`). CI coverage is a **sibling** of
Validation (`.github/workflows/coverage.yml` on clang-builder) — Validation
release cells use `--disable-coverage` and do not run `make coverage`. The
Coverage workflow publishes the markdown to the Actions job Summary and a
**`coverage-summary`** artifact.

### Static analysis (clang-tidy / cppcheck)

```bash
make tidy       # regenerate compile_commands.json + clang-tidy (demo_tidy_surface)
make cppcheck   # cppcheck on headers / tests / demos
```

`make tidy` forces **debug**, **no sanitizers**, **no coverage** for the
Makefile-written `compile_commands.json` (gitignored; no bear). Single TU:
`demos/demo_tidy_surface.cpp` (gtest-free; avoids parsing Google Test; also the
coverage companion). Policy in `.clang-tidy` reports header diagnostics only
under `mlvlib/`. CI: `.github/workflows/clang-tidy.yml` — single **clang-builder**
job on every push/PR (`cxxstd=auto`), beside Validation.
cppcheck: `.github/workflows/cppcheck.yml` (ubuntu-24.04 / cppcheck 2.13.x).

## macOS

Requires Xcode Command Line Tools (15.3+ for C++20 `<format>`) and Google Test
for the test suite:

```bash
xcode-select --install
brew install googletest
./configure --enable-tests --enable-demo
make && make test && make demo
make coverage               # obj/coverage; llvm-cov / xcrun llvm-cov via merge-gcov.py
```

- Google Test is auto-detected from Homebrew (`brew --prefix googletest`,
  `/opt/homebrew/opt/googletest`, `/usr/local/opt/googletest`), MacPorts
  (`/opt/local`), or `pkg-config`, with `-Wl,-rpath` added automatically for
  `dyld`.
- `BUILD_TYPE=addrsan` automatically runs ASan + UBSan and skips LeakSanitizer
  (unsupported by Apple Clang on macOS). `BUILD_TYPE=threadsan` works out of
  the box on Apple Silicon and Intel Macs.
- To build with Homebrew LLVM instead of Apple Clang:
  `./configure --with-cxx=/opt/homebrew/opt/llvm/bin/clang++` (pairs with the
  matching `llvm-cov` automatically).

## Documentation

- [docs/API.md](docs/API.md) — API overview
- [docs/IMPLEMENTATION.md](docs/IMPLEMENTATION.md) — Internal design, Drepper 3-state futex protocol, and invariants
- [docs/deepdive/SpinLock_Analysis.md](docs/deepdive/SpinLock_Analysis.md) — SpinLock correctness deep dive

## Git / releases

- Prefer **rebase merge** into `main` so each landed commit stays a Conventional Commit. CI runs commitlint on PRs and on pushes to any branch (tag pushes skipped).
- Canonical SemVer is cut by **semantic-release** on `main` only (GitHub Release + `v*` tag + `mlvlib/version.hpp`). Dev/PR identity: `git describe --tags --match 'v*' --always`.
- Node / semantic-release / commitlint live in the shared **[MLV-WIP/release-tooling](https://github.com/MLV-WIP/release-tooling)** repo; this project only has thin workflow wrappers and project-specific `scripts/set-version.py`.

Enable local hooks:

```bash
# Cursor-safe (recommended): chain .githooks through Cursor agent-hooks
./scripts/ensure-githooks-chain.sh

# Or point hooksPath at .githooks directly (fine outside Cursor):
# git config core.hooksPath .githooks

# Optional: clone release-tooling next to this repo for offline commitlint config
# git clone git@github.com:MLV-WIP/release-tooling.git ../release-tooling
```

`.githooks/pre-push` aborts if `HEAD` is trunk or if the push destination is trunk (including when a feature branch’s upstream is wrongly `origin/main`).  
`.githooks/commit-msg` runs commitlint (`@commitlint/cli@^21.2.1`; requires **Node ≥ 22.12**) using the shared release-tooling config (`RELEASE_TOOLING_REF` default `v1.4.0`).

## License

BSD 3-Clause. See [LICENSE](LICENSE).
