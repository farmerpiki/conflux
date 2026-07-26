#!/usr/bin/env bash
# Weekly verification beyond the pull-request matrix.
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source_dir="$(cd "$script_dir/.." && pwd)"
artifact_dir="${SCHEDULED_ARTIFACT_DIR:-/tmp/conflux-scheduled-artifacts}"
mkdir -p "$artifact_dir"

preset_dir() {
    python3 "$source_dir/scripts/cmake-preset-build-dir.py" "$source_dir" "$1"
}

tsan_dir="$(preset_dir tsan-clang-libcxx)"
fuzz_dir="$(preset_dir fuzz-clang-stdcxx)"
release_dir="$(preset_dir release-clang-libcxx)"

cleanup() {
    rm -rf "$tsan_dir" "$fuzz_dir" "$release_dir"
}
trap cleanup EXIT

{
    cmake --version | head -1
    ninja --version
    python3 --version
    clang++ --version | head -1
    clang-scan-deps --version | head -1
    g++-16 --version | head -1
    pkg-config --modversion \
        liburing \
        openssl \
        libnghttp2 \
        libpq \
        libdeflate \
        libzstd \
        libxxhash \
        libbrotlienc \
        libbrotlidec
} >"$artifact_dir/toolchain-versions.txt"

"$source_dir/scripts/run-sanitizer-matrix.sh" --only tsan-clang-libcxx
"$source_dir/scripts/run-fuzz-smoke.sh"

cmake --preset release-clang-libcxx -S "$source_dir" \
    -DCONFLUX_PG_TEST_CONNINFO="${PG_TEST_CONNINFO:-}"
cmake --build --preset release-clang-libcxx
"$source_dir/scripts/run-ctest.sh" \
    --test-dir "$release_dir" \
    --output-on-failure \
    --no-tests=error

capability_bin="$(find "$release_dir" -type f -name conflux_capability_report_example -perm -0100 -print -quit)"
if [[ -z "$capability_bin" ]]; then
    printf 'scheduled verification: capability report executable is missing\n' >&2
    exit 1
fi
timeout 10s "$capability_bin" >"$artifact_dir/capability-report.txt"
