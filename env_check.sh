#!/bin/bash
# build file for OmniOperatorJit
# Copyright (c) Huawei Technologies Co., Ltd. 2021-2022. All rights reserved.

set -e
source "$(dirname "${BASH_SOURCE[0]}")/build_scripts/linker_flags.sh"

# print_usage
print_usage() {
  echo "
  Usage:
    build.sh [--stringview-enable] [type]

  Types:
    --stringview-enable                = Enable optional StringView native support
    [default]                          = Enable Default Options (equivalent to Release)
    package                            = Enable Package
    release                            = Enable Release
    test                               = Enable Build and Test
    coverage-java                      = Enable Enable coverage for Java
    coverage-c++                       = Enable Enable coverage for C++
  "
}

# if JAVA_HOME is not set,
# prompt to set to detected location before exiting
check_java_home() {
  if [ -z "$JAVA_HOME" ]; then
    local java=$(which java|xargs readlink -f)

    echo "ERROR: JAVA_HOME is not set!"
    echo "If it's ${java%/bin/java},"
    echo "you can set it as follows:"
    echo "export JAVA_HOME=${java%/bin/java}"
    echo ""
    echo "Please set JAVA_HOME and try again"
    exit 1
  fi
}

# if OMNI_HOME is not set,
# prompt to set to suggested location before exiting
check_omni_home() {
  if [ -z "$OMNI_HOME" ]; then
    echo "ERROR: OMNI_HOME is not set!"
    echo "You can set it as follows:"
    echo "for system level configuration (requiring root privilege),"
    echo "export OMNI_HOME=/opt"
    echo "or for user level configuration,"
    echo "export OMNI_HOME=$HOME/opt"
    echo ""
    echo "Please set OMNI_HOME and try again"
    exit 1
  fi
}

setup_build() {
  echo "OMNI_HOME = $OMNI_HOME"
  [ ! -d "$OMNI_HOME/lib" ] && mkdir -p $OMNI_HOME/lib

  echo "LIB_HOME = $OMNI_HOME/lib, LD_LIBRARY_PATH = $LD_LIBRARY_PATH"
  rm -rf  $OMNI_HOME/lib/libboostkit*.so $OMNI_HOME/*-binding
}

# the current solution is to build from source manually
# the future plan is to use conan to manage all the dependencies
setup_dependencies() {
  local open_source_dir="open_source"
  local workspace=$(pwd)
  mkdir -p ${workspace}/${open_source_dir}
}

check_ninja() {
  if ! command -v ninja &> /dev/null; then
    echo "ERROR: Ninja is not installed!"
    echo "Ninja is required for optimized build performance."
    echo "Please install Ninja and try again."
    exit 1
  else
    echo "Ninja version: $(ninja --version)"
  fi
  # 检查LLD（兼容ld.lld/lld两种命令）
  if ! command -v ld.lld &> /dev/null && ! command -v lld &> /dev/null; then
    echo "WARN: LLD linker is not installed!"
  fi

  # 检查ccache
  if ! command -v ccache &> /dev/null; then
    echo "WARN: ccache is not installed!"
  fi
}

# package build_script/build.sh functionality here
build() {
  local workspace=$(pwd)
  export OMNI_COMPILER_THREAD_COUNT=${OMNI_COMPILER_THREAD_COUNT:-2}
  echo "OMNI_COMPILER_THREAD_COUNT=${OMNI_COMPILER_THREAD_COUNT}"
  bash "$workspace/build_scripts/build.sh" "$@"
  cd $workspace
}
