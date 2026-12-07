# CLAUDE.md

RetractorDB: a C++23 stream-processing engine (`src/`), built with Conan 2, CMake and Ninja.

Work from `build/Debug`:

```bash
ninja               # build
ninja install       # install to ~/.local/bin - integration tests run the installed programs
ninja test          # unit + integration tests
ninja cformat       # format C++/CMake sources
```

Tests live in `test/UnitTest` (GoogleTest) and `test/IntegrationTest` (one directory per scenario, registered in its `CMakeLists.txt`). After changing files under `test/`, run `cmake .` in `build/Debug`, then `ninja`.

Source comments are in Polish.
