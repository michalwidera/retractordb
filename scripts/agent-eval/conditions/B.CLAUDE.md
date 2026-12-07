# CLAUDE.md

## Build

Conan 2 + CMake + Ninja, set up through `scripts/buildrdb.sh` (options in its usage text). Day-to-day work runs from `build/Debug`: `ninja`, `ninja install` (to `~/.local/bin`, no sudo), `ninja test`, `ninja test-valgrind`, `ninja cformat`. macOS and platform code: the `macos-build` skill; CI in Docker (`ninja test-ci`): the `local-ci` skill.

`ctest` and `ninja test*` return the tail of their output and the path of the full log; read the log instead of re-running the tests.

Integration tests run the installed binaries from the build copy of `test/`; `it_provenance_guard` stops them when either is stale. `cmake .` refreshes the copy and deletes the built unit-test binaries, so `ninja` follows it. Unit tests have no such guard: rebuild before `ctest`.

## Code Style

- C++23, clang-format: `ninja cformat` before a commit.
- Source comments in Polish - intentional. Polish diacritics in comments are allowed (human decision of 2026-10-24); an edited comment follows the spelling of its surroundings and never strips diacritics from a comment that has them.
- Include order - 5 blocks separated by blank lines, sorted case-insensitively within each block. `IncludeBlocks: Preserve` makes blank lines barriers that `cformat` never moves includes across, so keep the blocks by hand:

```cpp
#include "own.hpp"            // 1. own header (.cpp only)

#include <fcntl.h>            // 2. C/POSIX  (<*.h>)

#include <algorithm>          // 3. C++ stdlib  (<name>)

#include <spdlog/spdlog.h>    // 4. third-party

#include "myproject.hpp"      // 5. project headers ("...")
```

- RQL written or edited in a session - tests, examples, documentation - uses only the current syntax: `BINFILE` / `TEXTFILE` / `DEVICE`, and `MIN(s)` / `MAX(s)` / `AVG(s)` / `SUMC(s)` instead of the postfix forms. `rule_guards` keeps a ratchet on `.rql` files; RQL inside Markdown is unchecked. Copying from an older file is no exception; the only exception is a test whose subject is the deprecated form itself.
