#!/usr/bin/env bash

set -euo pipefail

project_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
build_directory="${project_root}/build-coverage"
coverage_file="${build_directory}/coverage.info"
filtered_file="${build_directory}/coverage.filtered.info"

cmake \
    -S "${project_root}" \
    -B "${build_directory}" \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug \
    -DLCB_BUILD_EXAMPLES=OFF \
    -DLCB_ENABLE_COVERAGE=ON
cmake --build "${build_directory}"
ctest --test-dir "${build_directory}" --output-on-failure

lcov \
    --capture \
    --directory "${build_directory}" \
    --output-file "${coverage_file}" \
    --ignore-errors mismatch
lcov \
    --remove "${coverage_file}" \
    "${project_root}/tests/*" \
    "/usr/*" \
    --output-file "${filtered_file}" \
    --ignore-errors unused
lcov --summary "${filtered_file}"
