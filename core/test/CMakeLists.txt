# Limit concurrent template-heavy test compilations on the Actions coverage worker.
# Only test objects use the smaller debug format. Production libraries retain their build flags.
if (IS_COVERAGE_BUILD AND "$ENV{OMNI_CI_COVERAGE}" STREQUAL "1" AND CMAKE_GENERATOR STREQUAL "Ninja")
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS omni_coverage_tests=6)
    set(CMAKE_JOB_POOL_COMPILE omni_coverage_tests)
    add_compile_options(-O1 -g1)
endif ()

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
            )

    # find gtest package
    find_package(GTest REQUIRED)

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
    $<$<BOOL:${ENABLE_BENCHMARK}>:benchmark::benchmark>)
    target_compile_options(${OM_TEST_TARGET} PUBLIC -g -O2 -fPIC)

    # dependent include
    target_include_directories(${OM_TEST_TARGET} PRIVATE {GTEST_INCLUDE_DIRS})

    # discover tests
    gtest_discover_tests(${OM_TEST_TARGET} DISCOVERY_TIMEOUT 600)
endif ()