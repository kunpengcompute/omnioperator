#!/bin/bash

install_folly() {
  local workspace=$1
  local compiler_version
  compiler_version=$("${CXX:-g++}" -dumpfullversion -dumpversion) || return 1
  local folly_tag="v2024.07.01.00"
  local folly_options=(-DFOLLY_NO_EXCEPTION_TRACER=ON)
  if [[ ${compiler_version%%.*} == 7 ]]; then
    folly_tag="v2020.10.12.00"
    folly_options=()
  fi

  if [[ -n ${FOLLY_HOME:-} ]]; then
    if [[ ! -d $FOLLY_HOME ]]; then
      echo "FOLLY_HOME does not exist: $FOLLY_HOME" >&2
      return 1
    fi
    echo "Using FOLLY_HOME=$FOLLY_HOME with compiler $compiler_version"
    return
  fi

  local source_dir="$workspace/open_source/folly-$folly_tag-$compiler_version"
  local install_dir="$source_dir/install"
  echo "Building Folly $folly_tag with compiler $compiler_version in $source_dir"
  rm -rf "$source_dir"
  mkdir -p "$workspace/open_source"
  git clone --branch "$folly_tag" --depth=1 https://gitee.com/mirrors/folly.git "$source_dir"
  if [[ $folly_tag == v2020.10.12.00 ]]; then
    git -C "$source_dir" apply "$workspace/build_scripts/patches/folly-runtime-sigstack.patch" \
      "$workspace/build_scripts/patches/folly-system-deps.patch"
  fi
  cmake -S "$source_dir" -B "$source_dir/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$install_dir" \
    -DBUILD_TESTS=OFF -DFOLLY_HAVE_INT128_T=ON \
    -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    "${folly_options[@]}" \
    "${cmake_linker_flags[@]}"
  cmake --build "$source_dir/build" --parallel "${OMNI_COMPILER_THREAD_COUNT:-$(nproc)}"
  cmake --install "$source_dir/build"
  export FOLLY_HOME="$install_dir"
  echo "Installed Folly $folly_tag in $FOLLY_HOME"
}
