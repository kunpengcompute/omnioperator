#!/bin/bash
# Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.

select_cmake_linker_flags() {
  cmake_linker_flags=()
  local probe
  probe=$(mktemp) || return 0
  if printf 'int main(void) { return 0; }\n' |
      ${CC:-cc} -fuse-ld=lld -x c - -o "$probe" >/dev/null 2>&1 &&
     printf 'int main() { return 0; }\n' |
      ${CXX:-c++} -fuse-ld=lld -x c++ - -o "$probe" >/dev/null 2>&1; then
    cmake_linker_flags=(-DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=lld -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld)
  fi
  rm -f -- "$probe"
}
