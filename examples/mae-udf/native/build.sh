#!/usr/bin/env bash
set -euo pipefail

fail() {
    printf 'MAE UDF build: %s\n' "$*" >&2
    exit 1
}

build_type=Release
build_options=()
jobs=
while (($#)); do
    case "$1" in
        --debug) build_type=Debug ;;
        --clean) build_options=(--clean-first) ;;
        -j)
            [[ ${2:-} =~ ^[1-9][0-9]*$ ]] || fail "-j requires a positive integer"
            jobs=$2
            shift
            ;;
        -h|--help)
            printf 'Usage: OMNI_HOME=/path/to/omni-sdk bash %s [--debug] [--clean] [-j JOBS]\n' "${0##*/}"
            exit 0
            ;;
        *) fail "unknown option: $1 (see --help)" ;;
    esac
    shift
done

[[ -n ${OMNI_HOME:-} && -d $OMNI_HOME ]] || fail "set OMNI_HOME to an existing Omni SDK directory"
command -v cmake >/dev/null || fail "cmake is required"
command -v file >/dev/null || fail "file is required to verify the built library"
[[ $(uname -s) == Linux ]] || fail "run this script in the target Linux container"
case "$(uname -m)" in
    aarch64|arm64) elf_arch='ARM aarch64' ;;
    x86_64|amd64) elf_arch='x86-64' ;;
    *) fail "unsupported architecture: $(uname -m)" ;;
esac
if [[ -z $jobs ]]; then
    jobs=$(nproc 2>/dev/null || printf '1\n')
fi

source_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
sdk_dir=$(cd -- "$OMNI_HOME" && pwd -P)
build_dir=/tmp/mae-udf-build
cmake -S "$source_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE="$build_type" -DOMNI_HOME="$sdk_dir"
cmake --build "$build_dir" --parallel "$jobs" "${build_options[@]}"

built_library="$build_dir/libmae_udf.so"
[[ -f $built_library ]] || fail "expected build output missing: $built_library"
description=$(LC_ALL=C file -b -- "$built_library")
[[ $description == "ELF 64-bit LSB shared object, $elf_arch,"* ]] ||
    fail "unexpected output architecture or format for $built_library: $description"

artifact="$sdk_dir/udf/libmae_udf.so"
mkdir -p -- "$sdk_dir/udf"
staged_library=$(mktemp -- "$sdk_dir/udf/.libmae_udf.so.XXXXXX")
trap 'rm -f -- "$staged_library"' EXIT
install -m 755 -- "$built_library" "$staged_library"
mv -fT -- "$staged_library" "$artifact"
trap - EXIT
ls -lh -- "$artifact"
printf '%s: %s\n' "$artifact" "$description"
