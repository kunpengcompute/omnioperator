#!/usr/bin/env bash
# Copyright (c) 2026 OmniOperator contributors
# SPDX-License-Identifier: MulanPSL-2.0

# The openEuler PR build and UT workflows call this entry point from the checkout's parent.
set -euo pipefail

case "${1:-}" in
    package)
        target=package
        export OMNI_COMPILER_THREAD_COUNT="${OMNI_COMPILER_THREAD_COUNT:-32}"
        ;;
    coverages_cpp)
        target=coverage-c++
        export OMNI_CI_COVERAGE=1
        export OMNI_COMPILER_THREAD_COUNT="${OMNI_COMPILER_THREAD_COUNT:-24}"
        ;;
    *) echo "Usage: $0 {package|coverages_cpp}" >&2; exit 2 ;;
esac

export OMNI_HOME
OMNI_HOME=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
case "${jdk_version:-8}" in
    8) export JAVA_HOME=/opt/buildtools/bisheng-jdk1.8.0_342 ;;
    17) export JAVA_HOME=/opt/buildtools/bisheng-jdk-17.0.18 ;;
    *) echo "Unsupported JDK: $jdk_version" >&2; exit 2 ;;
esac
export MAVEN_HOME=/opt/buildtools/apache-maven-3.9.9
export PROTOBUF_HOME=/opt/buildtools/Protobuf-3.21.9
export Protobuf_ROOT="$PROTOBUF_HOME"
export Protobuf_PROTOC_EXECUTABLE="$PROTOBUF_HOME/bin/protoc"
export CMAKE_PREFIX_PATH="$PROTOBUF_HOME${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
export PATH="$MAVEN_HOME/bin:$HOME/.local/bin:$PROTOBUF_HOME/bin:$JAVA_HOME/bin:$PATH"

lib_dirs="/opt/buildtools/libboundscheck/lib:$PROTOBUF_HOME/lib:/usr/local/lib:/usr/local/lib64"
include_dirs="/opt/buildtools/libboundscheck/include:/opt/buildtools/rapidjson/include:/opt/buildtools"
include_dirs="$include_dirs:$PROTOBUF_HOME/include:$JAVA_HOME/include:/usr/local/include"
export LD_LIBRARY_PATH="$lib_dirs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export LIBRARY_PATH="$lib_dirs${LIBRARY_PATH:+:$LIBRARY_PATH}"
export C_INCLUDE_PATH="$include_dirs${C_INCLUDE_PATH:+:$C_INCLUDE_PATH}"
export CPLUS_INCLUDE_PATH="$include_dirs:/usr/local/include/orc${CPLUS_INCLUDE_PATH:+:$CPLUS_INCLUDE_PATH}"

cache=/home/jenkins/agent/build_cache
export CCACHE_DIR="$cache/.ccache"
mkdir -p "$OMNI_HOME/lib" "$CCACHE_DIR"
export PATH="/usr/lib64/ccache:$PATH"
export MAVEN_OPTS="${MAVEN_OPTS:-} -Dmaven.repo.local=$cache/.maven_cache"

# env_check.sh stages these two sources from adjacent directories.
cd "$OMNI_HOME/.."
git clone --depth 1 --branch v1.1.16 https://gitcode.com/openeuler/libboundscheck.git libboundscheck
git clone --depth 1 --branch v3.11.3 https://gitee.com/mirrors/nlohmann-json.git json
cd "$OMNI_HOME"
# Leave a resource sample in the log even if the worker is terminated mid-build.
if [[ "$target" == coverage-c++ ]]; then
    (
        while true; do
            for stat in memory.current memory.max memory.events memory/memory.usage_in_bytes memory/memory.limit_in_bytes; do
                if [[ -r "/sys/fs/cgroup/$stat" ]]; then
                    echo "$stat: $(cat "/sys/fs/cgroup/$stat")"
                fi
            done
            df -h . || true
            sleep 120
        done
    ) &
    monitor=$!
    trap 'kill "$monitor" 2>/dev/null || true' EXIT
fi
bash build.sh "$target"
