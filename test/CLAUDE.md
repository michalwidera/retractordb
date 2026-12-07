# Test tree - known pitfalls

Enforced elsewhere and not repeated here: stale installed binaries or a stale build copy of `test/IntegrationTest/` (`it_provenance_guard`), semicolons inside an `add_test` `-c` argument (`harness_command_integrity`), `cmake -E compare_files` instead of `compare.sh` and the form of `DISABLED` (`rule_guards`), requirement IDs and `covers` (`st_req_trace`; the syntax is in `scripts/req-trace.py`). Diagnosing a CI failure: `scripts/collect-test-failures.py`.

### Installed binary, build copy, namespaces

A program called by name runs the *installed* binary, and the script runs from its *build copy*: after editing an integration `.sh` and the C++ it exercises, `cmake . && ninja && ninja install && ctest`. Some tests name a build-tree target instead (`$<TARGET_FILE:...>`, `${CMAKE_BINARY_DIR}/src/...`) - the registered command (`ctest -N -V -R '<test name>'`) shows which. Every integration directory gets its own `RDB_NAMESPACE`, `TMPDIR` and `RESOURCE_LOCK` from the `add_test` macro, which documents the opt-out `IT_NO_NAMESPACE`; the engine logs to `$TMPDIR/xretractor.log`, not to the working directory.

### Requirement versions

Bump the `~N` of a requirement ID when the meaning of the requirement changes, not for an editorial fix: every `covers` of the old version then fails until someone has re-read that test against the new text.

### Fault hooks for races

A race cannot be ordered on demand, and a timing probe measures whether the window closed in time, not whether it is gone. A test that guards a race therefore opens the window through a fault hook read by the engine (`git grep -o 'RDB_FAULT_[A-Z_]*' -- src` lists them) and asserts on an observable that cannot lie. Do not assert on the server's stdout redirected to a file: it is block-buffered, and a grep reports a gate that is merely unflushed as a gate that is stuck. A fix with two sides gets one check per side, including the mirror defect, so that a "refuse always" fix cannot pass. The history of each such test is in the `README.md` of its directory under `test/IntegrationTest/`; read it before changing the test or the code it guards.

### Ablation: shape and value in separate tests

Under the all-off ablation build (*Ablation floor* in the root `CLAUDE.md`) only an assertion that a pass **fired** may be disabled. A ctest entry that also asserts the computed result has to be split, because a single `DISABLED` takes the result assertion down together with the shape assertion. `it_issue202_hash_shift_e2e` is the worked example, split on 2026-09-06 into `-shape` and `-value`: its one `cmp matched CC` pinned `Val` and `Lat` at the same time, so it could never be green under ablation, and disabling it removed the only end-to-end place where the tail divergence between `(A>2)#(B>1)` and `(A#B)>3` was visible at all.

### Valgrind copies check code, not tests

Each unit-test binary gets a `ut_<x>-valgrind` copy, but not every case belongs in it. A case leaves the copy when its cost goes into test code (an independent model, oracle tables) or into repeating an already checked path on larger data, and the union of `src/` lines covered by the binaries with a `-valgrind` copy stays the same without it - `scripts/vg-coverage-diff.py` measures that. The lists are `RDB_UT_VALGRIND_SKIP` and `RDB_UT_VALGRIND_FILTER_<x>` in `test/UnitTest/CMakeLists.txt`, each entry with its reason; the ordinary `ut_<x>` always runs every case. A new case that takes more than about a minute under Valgrind is either added to a list or kept with a stated reason. Equal line coverage is not equal memory behaviour, so a case whose allocations grow with the size it tests deserves a second look before it is excluded.

An integration `-vg-` variant exists to put under Valgrind `src/` lines that the unit copies do not reach; one whose lines all lie in the unit copies or in the other variants goes. New variants use `it_add_vg_test` in `test/IntegrationTest/CMakeLists.txt`, which runs every project program of the scenario under Valgrind; the measurement of 2026-11-28 and how to repeat it are in the comment above that macro.
