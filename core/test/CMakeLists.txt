aux_source_directory(${CMAKE_CURRENT_LIST_DIR} TEST_ROOT_SRCS)
include_directories(/usr/lib/llvm-15/include)

if (DEFINED ENABLE_DT AND ENABLE_DT STREQUAL "ON")
    add_subdirectory(util)
    add_subdirectory(dt)
else ()
    # configure
    add_subdirectory(compute)
    add_subdirectory(operator)
    add_subdirectory(plannode)
    add_subdirectory(util)
    add_subdirectory(vector)
    add_subdirectory(function)
    add_subdirectory(memory)
    add_subdirectory(vectorization)
    add_subdirectory(io)
    add_subdirectory(reader/tablescan)
    add_subdirectory(reader/filesystem)
    add_subdirectory(reader/io/arrowadapter)
    add_subdirectory(reader/io/orcfile)
    add_subdirectory(reader/parquet)
if (DEFINED ENABLE_BENCHMARK AND ENABLE_BENCHMARK STREQUAL "ON")
    find_package(benchmark REQUIRED)
    add_subdirectory(benchmark)
endif ()
    add_subdirectory(parser)
    add_subdirectory(type)
    add_subdirectory(codegen)

    set(OM_TEST_TARGET omtest)
    set(MY_LINK
            optest
            testutil
            vectest
            memtest
            functest
            parsertest
            typetest
            codegentest
            planNodeTest
            computeTest
            vectorizationTest
            ioTest
            tablescantest
            filesystemtest
            arrowadaptertest
            orcfiletest
            parquettest
            )

    # find gtest package
    find_package(GTest REQUIRED)
    find_package(folly REQUIRED)
    find_package(gflags REQUIRED)

    # A small, independently linkable regression gate. Do not pull in operator
    # benchmarks, Arrow, or an installed copy of Omni's shared libraries.
    set(OMNI_TARGET_PROCESSOR "${CMAKE_SYSTEM_PROCESSOR}")
    if(NOT OMNI_TARGET_PROCESSOR)
        set(OMNI_TARGET_PROCESSOR "${CMAKE_HOST_SYSTEM_PROCESSOR}")
    endif()
    string(TOLOWER "${OMNI_TARGET_PROCESSOR}" OMNI_TARGET_ARCH)
    if(OMNI_TARGET_ARCH MATCHES "^(aarch64|arm64)$")
        enable_language(ASM)
        file(GLOB UB_MEMORY_CASES CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/memory/*.cpp")
        add_executable(ub_memory_gtest EXCLUDE_FROM_ALL
            ${UB_MEMORY_CASES}
            vector/ub_shared_view_test.cpp
            ${SOURCE_ROOT}/src/operator/hashmap/crc32_X4.S
            ${SOURCE_ROOT}/src/operator/aggregation/container_vector.cpp
            ${SOURCE_ROOT}/src/vectorization/Status.cpp)
        target_include_directories(ub_memory_gtest PRIVATE ${SOURCE_ROOT}/src/memory ${SOURCE_ROOT}/test)
        if(ENABLE_REMOTE_MEMORY)
            target_compile_definitions(ub_memory_gtest PRIVATE ENABLE_REMOTE_MEMORY)
        endif()
        target_link_libraries(ub_memory_gtest PRIVATE ${OMNI_VECTOR_SO} util
            ${GTEST_BOTH_LIBRARIES} pthread dl boundscheck jemalloc fmt::fmt)
    else()
        message(STATUS "Skipping ub_memory_gtest on non-aarch64 processor: ${OMNI_TARGET_PROCESSOR}")
    endif()

    file(GLOB UB_OPERATOR_CASES CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/operator/ub_*_test.cpp")
    add_executable(ub_operator_gtest EXCLUDE_FROM_ALL
        ${UB_OPERATOR_CASES}
        operator/aggregator/typed_aggregator_input_test.cpp
        operator/join_distinct_build_test.cpp
        operator/join_adaptive_seed_test.cpp
        operator/aggregator/min_aggregator_test.cpp
        operator/aggregator/max_aggregator_test.cpp)
    target_include_directories(ub_operator_gtest PRIVATE
        ${SOURCE_ROOT}/src/util ${SOURCE_ROOT}/src/operator/algorithm ${SOURCE_ROOT}/test)
    target_link_libraries(ub_operator_gtest PRIVATE testutil ${OMNI_OPERATOR_SO}
        ${OMNI_CODEGEN_SO} ${OMNI_VECTOR_SO} util ${GTEST_BOTH_LIBRARIES}
        gmock pthread dl boundscheck jemalloc fmt::fmt LLVM-15 re2::re2 Folly::folly z-ng)

    # Fast, isolated cache ownership check. The regular omtest target also
    # contains this source, but linking it requires every unrelated test suite.
    add_executable(bhjCacheTest EXCLUDE_FROM_ALL
        operator/broadcast_hash_table_cache_test.cpp)
    target_link_libraries(bhjCacheTest PRIVATE
        ${GTEST_BOTH_LIBRARIES}
        testutil memory type ${OMNI_CODEGEN_SO} ${OMNI_OPERATOR_SO} ${OMNI_VECTOR_SO}
        gtest gmock pthread stdc++ dl LLVM-15 re2::re2 Folly::folly z-ng)
    target_include_directories(bhjCacheTest PRIVATE
        ${SOURCE_ROOT}/src/util ${SOURCE_ROOT}/src/operator/algorithm ${SOURCE_ROOT}/test)

    # compile a executable file
    add_executable(${OM_TEST_TARGET} ${ROOT_SRCS} ${TEST_ROOT_SRCS})
    # dependent libraries
    target_link_libraries(${OM_TEST_TARGET}
            ${GTEST_BOTH_LIBRARIES}
            ${SOURCE_LINK}
            -Wl,--whole-archive
            ${MY_LINK}
            -Wl,--no-whole-archive
            gtest
            gmock
            pthread
            stdc++
            dl
            LLVM-15
            re2::re2
            Folly::folly
            gcov
            z-ng
    $<$<BOOL:${ENABLE_BENCHMARK}>:benchmark::benchmark>)
    target_compile_options(${OM_TEST_TARGET} PUBLIC -g -O2 -fPIC)

    # dependent include
    target_include_directories(${OM_TEST_TARGET} PRIVATE {GTEST_INCLUDE_DIRS})

    # discover tests
    gtest_discover_tests(${OM_TEST_TARGET} DISCOVERY_TIMEOUT 600)
endif ()
