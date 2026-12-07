---
name: macos-build
description: Budowa i testy RetractorDB na macOS (Apple silicon) - scripts/macos-build.sh, brak Valgrinda (zamiast niego build z RDB_SANITIZE), słabszy czas rzeczywisty, launchd zamiast systemd. Zawiera też reguły kodu platformowego - kanarki, RDB_PLATFORM_FALLBACKS, zakres weryfikacji Darwina. Wywołaj przy budowie lub testach na macOS, przy czytaniu wyników z Darwina oraz przed pisaniem lub przeglądem kodu platformowego, sondy albo gałęzi zapasowej.
---

# macOS i kod platformowy

**Build:** `scripts/macos-build.sh` (usage in its header; one pass with a log in `build/macos-build.log`). Verified only on Apple silicon with macOS 27 and Apple clang 21; Xcode 16.3+ CLT and deployment target 14.4+ are the minimum forced by `std::print`, not a verified configuration. Reading results:
- **No Valgrind** on Apple silicon; the counterpart of `ninja test-valgrind` is a `-DRDB_SANITIZE=address,undefined` build (`--sanitize`).
- **Real time is weaker by design**: SCHED_FIFO per thread only, no affinity masks, `mlockall` gives ENOSYS, no PREEMPT_RT counterpart. macOS is a development platform, not a measurement one.
- **The service is launchd**: `launchctl kickstart -k`, identity from `XPC_SERVICE_NAME`, no `.service` unit in the package.

## Platform code

A platform branch is chosen through `RDB_HAS_*` from `generated/platformConfig.h` (probes in `cmake/PlatformChecks.cmake`), never by OS name (`rule_guards` checks `#if` in `src/`).
- **Canaries** are the only place an OS name may appear: a check that fails loudly (`#error`, `static_assert`, a failing test, CMake `FATAL_ERROR`) when a probe gives an unexpected result on that OS, so a vanished macro cannot silently switch the build to a fallback. Use `RDB_OS_LINUX` / `RDB_OS_DARWIN` in a C++ expression - `static_assert(!RDB_OS_LINUX || RDB_HAS_X, "...")` - not in `#if`, where a missing constant silently evaluates to 0 (no `-Wundef`). A canary only fails; it never selects anything.
- **A fallback branch only by declaration**: a probe whose 0 selects the weaker branch has that 0 declared in `RDB_PLATFORM_FALLBACKS`; an undeclared 0 stops the configuration. A new fallback branch means a new controlled probe in `cmake/PlatformChecks.cmake`.
- **Darwin is not a verification target** for probe changes or the ablation floor: Linux results decide; the report names the Darwin branch as not verified, with its risk in one sentence.
