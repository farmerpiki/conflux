#!/usr/bin/env bash
# Build, run, and render the Clang source-based coverage lane.
set -euo pipefail

PRESET=coverage-clang-libcxx
CTEST_EXTRA=()

while (($# > 0)); do
    case "$1" in
        --)
            shift
            CTEST_EXTRA=("$@")
            break
            ;;
        *)
            printf 'unknown argument: %s\n' "$1" >&2
            printf 'usage: %s [-- <ctest-args>]\n' "$0" >&2
            exit 2
            ;;
    esac
done

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source_dir="$(cd "$script_dir/.." && pwd)"
build_dir="$(python3 "$source_dir/scripts/cmake-preset-build-dir.py" "$source_dir" "$PRESET")"
profile_dir="$build_dir/coverage/profiles"
report_dir="$build_dir/coverage/report"
merged_profile="$build_dir/coverage/merged.profdata"

resolve_llvm_tool() {
    local requested="$1"
    local fallback="$2"
    if [[ -n "$requested" ]]; then
        command -v "$requested"
        return
    fi
    local compiler
    compiler="$(sed -n 's/^CMAKE_CXX_COMPILER:[^=]*=//p' "$build_dir/CMakeCache.txt")"
    compiler="$(readlink -f "$compiler")"
    if [[ -x "$(dirname "$compiler")/$fallback" ]]; then
        command -v "$(dirname "$compiler")/$fallback"
        return
    fi
    command -v "$fallback"
}

cmake --preset "$PRESET" -S "$source_dir"
cmake --build --preset "$PRESET"

llvm_profdata="$(resolve_llvm_tool "${LLVM_PROFDATA:-}" llvm-profdata)"
llvm_cov="$(resolve_llvm_tool "${LLVM_COV:-}" llvm-cov)"

rm -rf "$profile_dir" "$report_dir"
rm -f "$merged_profile"
mkdir -p "$profile_dir" "$report_dir"

LLVM_PROFILE_FILE="$profile_dir/%m-%p.profraw" \
    "$source_dir/scripts/run-ctest.sh" \
        --test-dir "$build_dir" \
        --output-on-failure \
        --no-tests=error \
        "${CTEST_EXTRA[@]}"

mapfile -d '' coverage_objects < <(
    find "$build_dir/tests" -type f -perm -0100 -print0 | sort -z
)
if ((${#coverage_objects[@]} == 0)); then
    printf 'coverage: no test executables found below %s\n' "$build_dir/tests" >&2
    exit 1
fi

mapfile -d '' raw_profiles < <(find "$profile_dir" -type f -name '*.profraw' -print0 | sort -z)
if ((${#raw_profiles[@]} == 0)); then
    printf 'coverage: tests produced no raw profiles in %s\n' "$profile_dir" >&2
    exit 1
fi

"$llvm_profdata" merge -sparse "${raw_profiles[@]}" -o "$merged_profile"

object_args=("${coverage_objects[0]}")
for object in "${coverage_objects[@]:1}"; do
    object_args+=(-object "$object")
done

ignore_regex='(/tests/|/_deps/|/usr/)'
"$llvm_cov" report \
    "${object_args[@]}" \
    -instr-profile "$merged_profile" \
    -ignore-filename-regex "$ignore_regex" \
    | tee "$report_dir/summary.txt"
"$llvm_cov" show \
    "${object_args[@]}" \
    -instr-profile "$merged_profile" \
    -ignore-filename-regex "$ignore_regex" \
    -format=html \
    -output-dir "$report_dir/html" \
    -show-directory-coverage

printf 'coverage summary: %s\n' "$report_dir/summary.txt"
printf 'coverage HTML: %s\n' "$report_dir/html/index.html"
