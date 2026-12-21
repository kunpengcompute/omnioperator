#!/bin/bash
# Load product and component versions from build.ini.
# Priority: existing environment variable > build.ini.
# Safe to source from build scripts. Does not override a value already exported.

_OMNI_LOAD_VERSION_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
_OMNI_VERSION_INI="${OMNI_VERSION_INI:-${_OMNI_LOAD_VERSION_DIR}/../build.ini}"

_omni_ini_get() {
    local key="$1"
    [[ -f "${_OMNI_VERSION_INI}" ]] || return 0
    awk -v k="${key}" '
        /^\[.*\]/ { in_sec=($0 == "[build]") }
        in_sec && match($0, "^[[:space:]]*" k "[[:space:]]*=[[:space:]]*(.*)", arr) {
            gsub(/\r/, "", arr[1])
            gsub(/[[:space:]]+$/, "", arr[1])
            gsub(/^["\047]|["\047]$/, "", arr[1])
            print arr[1]
            exit
        }
    ' "${_OMNI_VERSION_INI}"
}

if [[ -z "${OMNI_PRODUCT_VERSION:-}" ]]; then
    OMNI_PRODUCT_VERSION="$(_omni_ini_get Product_Version)"
fi
if [[ -z "${OMNI_RUNTIME_VERSION:-}" ]]; then
    if [[ -n "${OmniOperatorJIT_Version:-}" ]]; then
        OMNI_RUNTIME_VERSION="${OmniOperatorJIT_Version}"
    else
        OMNI_RUNTIME_VERSION="$(_omni_ini_get OmniOperatorJIT_Version)"
    fi
fi

if [[ -z "${OMNI_PRODUCT_VERSION}" || -z "${OMNI_RUNTIME_VERSION}" ]]; then
    echo "ERROR: Product_Version or OmniOperatorJIT_Version is empty in ${_OMNI_VERSION_INI}" >&2
    return 1 2>/dev/null || exit 1
fi

export OMNI_PRODUCT_VERSION
export OMNI_RUNTIME_VERSION
export OmniOperatorJIT_Version="${OmniOperatorJIT_Version:-${OMNI_RUNTIME_VERSION}}"
export Product_Version="${Product_Version:-${OMNI_PRODUCT_VERSION}}"
