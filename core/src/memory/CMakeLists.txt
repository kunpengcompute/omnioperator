aux_source_directory(${CMAKE_CURRENT_LIST_DIR} MEM_POOL_LIST)
# Only Vector owns guard state. Some test executables link this archive directly.
list(FILTER MEM_POOL_LIST EXCLUDE REGEX "(^|/)ub_borrow_guard[.]cpp$")
set(MEM_TARGET memory)
add_library(${MEM_TARGET} ${MEM_POOL_LIST})

# dependent include
target_include_directories(${MEM_TARGET} PUBLIC /usr/local/include/jemalloc/)

# ${CMAKE_DL_LIBS}: dladdr() for the OMNI_MEM_DEBUG mem_probe in-process RA resolver.
# Empty on glibc >= 2.34 (dladdr is in libc), "-ldl" otherwise; benign in release builds.
target_link_libraries(${MEM_TARGET} PUBLIC jemalloc ${CMAKE_DL_LIBS})

target_sources(${MEM_TARGET} PRIVATE
    remote_memory/ordinary_remote_allocator.cpp
    remote_memory/remote_spill_memory.cpp
    remote_memory/shared_memory.cpp
    remote_memory/ub_dynamic_shmem_provider.cpp)
target_link_libraries(${MEM_TARGET} PUBLIC pthread)
if(ENABLE_REMOTE_MEMORY)
    find_path(UBSM_SDK_INCLUDE_DIR ubs_mem.h HINTS "$ENV{UBSM_SDK_INCLUDE_DIR}" "$ENV{OMNI_HOME}/lib/include/memory")
    if(NOT EXISTS "${UBSM_SDK_INCLUDE_DIR}/ubs_mem.h" OR NOT EXISTS "${UBSM_SDK_INCLUDE_DIR}/ubs_mem_def.h")
        message(FATAL_ERROR "Set UBSM_SDK_INCLUDE_DIR to the UBs Mem SDK header directory")
    endif()
    target_compile_definitions(${MEM_TARGET} PUBLIC ENABLE_REMOTE_MEMORY)
    target_include_directories(${MEM_TARGET} PRIVATE "${UBSM_SDK_INCLUDE_DIR}")
endif()
