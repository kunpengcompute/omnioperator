# Use the compiler's default linker when its driver cannot select LLD (e.g. GCC 7).
cmake_linker_flags=()
if printf 'int main() { return 0; }\n' | ${CXX:-c++} -x c++ - -fuse-ld=lld -o /dev/null >/dev/null 2>&1; then
  cmake_linker_flags=(-DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=lld -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld)
fi
