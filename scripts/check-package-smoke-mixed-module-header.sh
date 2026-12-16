#!/usr/bin/env bash
set -euo pipefail

source_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
generator="${CONFLUX_PACKAGE_SMOKE_GENERATOR:-Ninja}"
if [[ "$generator" == "Ninja" ]] && ! command -v ninja >/dev/null 2>&1; then
    printf 'mixed-module-header-smoke: skipped; Ninja generator unavailable\n'
    exit 0
fi
base="${TMPDIR:-/tmp}/conflux-package-smoke-mixed-module-header"
default_feature_set="$(python3 "$source_root/scripts/release-sku-field.py" "$source_root" release-http-api feature_set)"
default_components="$(python3 "$source_root/scripts/release-sku-field.py" "$source_root" release-http-api components)"
feature_set="${CONFLUX_PACKAGE_SMOKE_MIXED_FEATURE_SET:-$default_feature_set}"
components="${CONFLUX_PACKAGE_SMOKE_MIXED_COMPONENTS:-$default_components}"

if [[ "$components" == *http* || "$components" == *work* ]] && ! pkg-config --exists liburing; then
    printf 'mixed-module-header-smoke: skipped; liburing was not found by pkg-config\n'
    exit 0
fi

probe_dir="$base/probe"
probe_log="$base/probe.log"
rm -rf "$base"
mkdir -p "$base"
trap 'rm -rf "$base"' EXIT

if ! cmake -S "$source_root" -B "$probe_dir" -G "$generator" \
    -DCONFLUX_FEATURE_SET=core \
    -DCONFLUX_INTERFACE_MODE=MODULE_INTERFACE \
    -DCONFLUX_USE_IMPORT_STD=OFF \
    -DCONFLUX_BUILD_TESTS=OFF \
    -DCONFLUX_BUILD_EXAMPLES=OFF \
    -DCONFLUX_BUILD_BENCHMARKS=OFF \
    -DCONFLUX_BUILD_FUZZ=OFF >"$probe_log" 2>&1; then
    if grep -Eq 'requires CMake-discoverable C\+\+26 import std support|CXX_MODULES' "$probe_log"; then
        printf 'mixed-module-header-smoke: skipped; module interface unsupported by this toolchain\n'
        exit 0
    fi
    cat "$probe_log" >&2
    exit 1
fi
rm -rf "$probe_dir" "$probe_log"

"$source_root/scripts/run-install-tree-smoke.sh" \
    --source "$source_root" \
    --build-dir "$base/build" \
    --prefix "$base/prefix" \
    --smoke-build-dir "$base/smoke" \
    --components "$components" \
    --feature-set "$feature_set" \
    --generator "$generator" \
    --interface-mode MODULE_INTERFACE \
    --mixed-module-header-smoke \
    -- \
    "-DCMAKE_CXX_FLAGS_RELEASE=-O0 -DNDEBUG" \
    -DCONFLUX_USE_IMPORT_STD=OFF
