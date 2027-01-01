#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/../.." && pwd)"

usage() {
    printf 'Usage: %s <base-ref> <head-ref>\n' "$0"
}

die() {
    printf 'formatter: error: %s\n' "$*" >&2
    exit 1
}

is_cpp_file() {
    case "$1" in
        *.h|*.hpp|*.hh|*.c|*.cc|*.cpp|*.cxx)
            return 0
            ;;
        *)
            return 1
            ;;
    esac
}

main() {
    [[ "$#" -eq 2 ]] || {
        usage >&2
        exit 2
    }

    local base_ref="$1"
    local head_ref="$2"
    local merge_base
    local file
    local -a changed_files=()
    local -a cpp_files=()

    cd "${REPO_ROOT}"

    merge_base="$(git merge-base "${base_ref}" "${head_ref}")" \
        || die "cannot find merge-base for ${base_ref} and ${head_ref}"

    mapfile -d '' -t changed_files < <(
        git diff --name-only -z --diff-filter=ACMRT "${merge_base}" "${head_ref}" --
    )

    for file in "${changed_files[@]}"; do
        [[ -f "${file}" ]] || continue
        is_cpp_file "${file}" || continue
        cpp_files+=("${file}")
    done

    if [[ "${#cpp_files[@]}" -eq 0 ]]; then
        printf 'formatter: no changed C/C++ files to format\n'
        return 0
    fi

    printf 'formatter: found %d changed C/C++ files\n' "${#cpp_files[@]}"
    "${SCRIPT_DIR}/format.sh" "${cpp_files[@]}"
}

main "$@"
