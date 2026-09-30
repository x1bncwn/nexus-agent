#!/bin/sh
# Temporary clean-build gate wrapper (removed after the run).
# Sequence semantics: stop at first failure.
set -e
rm -rf build
cmake -B build -G Ninja
cmake --build build --target tests
ctest --test-dir build --output-on-failure
