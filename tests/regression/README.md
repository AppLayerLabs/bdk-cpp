# Regression tests

One Catch2 source file per topic. `tests/CMakeLists.txt` picks up every
`tests/regression/*.cpp` by itself (`file(GLOB ... CONFIGURE_DEPENDS)`), so a new
test file does not need a change there.

## Conventions

- Name the file after the behavior it tests (for example `abi-enum-domain.cpp`).
- Give the test cases a tag of their own, so they can be run alone
  (for example `[abi-enum-domain]`).
- Every file here is compiled into `bdkd-tests` in every build type. Shared
  helpers stay in the existing helper files.
- Do not open real network connections to other machines from these tests.
