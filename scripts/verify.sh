#!/usr/bin/env bash

set -euo pipefail

project_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
build_directory="${project_root}/build-verify"

cmake \
    -S "${project_root}" \
    -B "${build_directory}" \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug \
    -DLCB_ENABLE_SANITIZERS=ON
cmake --build "${build_directory}"
ctest --test-dir "${build_directory}" --output-on-failure

"${build_directory}/examples/recorder_pipeline" \
    "${build_directory}/recording.bin"
test "$(stat -c %s "${build_directory}/recording.bin")" -eq 262144
"${build_directory}/examples/ring_buffer_pipeline"
"${build_directory}/examples/lock_diagnostics"

cppcheck \
    --enable=warning,style,performance,portability \
    --error-exitcode=1 \
    --inline-suppr \
    --std=c11 \
    -I "${project_root}/include" \
    "${project_root}/src" \
    "${project_root}/examples" \
    "${project_root}/benchmarks"
