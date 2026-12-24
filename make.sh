#!/bin/bash
set -euo pipefail

if [ "${1:-}" = "clean" ]; then
    rm -rvf .vs* build jniLibs target lib out
else
    mkdir -p build
    cd build
    cmake ..
    cmake --build . -- -j8
    cd -
    # Smoke test: Pub/Sub + brokerless E2E file push
    bash ci/smoke-test.sh build
    # Functional tests: C++ API integration (Pub/Sub, unicast, binary/large payloads,
    # multiple subscribers, broker restart, E2E file transfer and discovery)
    (cd build && ctest --output-on-failure -R functional)
fi
