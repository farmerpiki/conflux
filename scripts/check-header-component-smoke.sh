#!/usr/bin/env bash
set -euo pipefail

root="${1:-$(pwd)}"
cd "$root"

build_root="${CONFLUX_HEADER_COMPONENT_SMOKE_BUILD_ROOT:-build/header-component-smoke}"

run_smoke() {
    local name=$1
    local feature_set=$2
    local target=$3
    local build_dir="$build_root/$name"

    printf 'header-component-smoke: configure %s (%s)\n' "$name" "$feature_set"
    cmake -S . -B "$build_dir" \
        -DCONFLUX_INTERFACE_MODE=HEADER_INTERFACE \
        -DCONFLUX_FEATURE_SET="$feature_set" \
        -DCONFLUX_BUILD_TESTS=OFF \
        -DCONFLUX_BUILD_BENCHMARKS=OFF \
        -DCONFLUX_BUILD_EXAMPLES=ON

    if [[ "$target" == "__all_header_smokes" ]]; then
        mapfile -t smoke_targets < <(
            cmake --build "$build_dir" --target help \
                | grep -oE 'conflux_header_smoke_[A-Za-z0-9_]+' \
                | sort -u
        )
        if ((${#smoke_targets[@]} == 0)); then
            printf 'header-component-smoke: no header smoke targets discovered for %s\n' "$name" >&2
            exit 1
        fi
        printf 'header-component-smoke: discovered %s header smoke targets\n' "${#smoke_targets[@]}"
        for smoke_target in "${smoke_targets[@]}"; do
            printf 'header-component-smoke: build target %s\n' "$smoke_target"
            cmake --build "$build_dir" --target "$smoke_target"
        done
        return
    fi

    printf 'header-component-smoke: build target %s\n' "$target"
    cmake --build "$build_dir" --target "$target"
}

run_smoke core core conflux_header_smoke_core
run_smoke json json conflux_header_smoke_json

if ! pkg-config --exists liburing; then
    printf 'header-component-smoke: skipped runtime/http cases; liburing was not found by pkg-config\n'
    printf 'header-component-smoke: ok\n'
    exit 0
fi

run_smoke work work conflux_header_smoke_runtime
run_smoke http-api http-api __all_header_smokes
run_smoke public-include-matrix http-api __all_header_smokes

printf 'header-component-smoke: ok\n'
