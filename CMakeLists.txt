# required cmake version
cmake_minimum_required(VERSION 3.14.1)

#project name
project(omni-runtime)

message(STATUS "Now processor is ${CMAKE_HOST_SYSTEM_PROCESSOR}")

# Versions come from build.ini. -DOMNI_RUNTIME_VERSION / -DOMNI_PRODUCT_VERSION
# or the same environment variables override the file, matching CI inputs.
function(omni_read_build_ini key out_var)
    set(_ini "${CMAKE_SOURCE_DIR}/build.ini")
    if(NOT EXISTS "${_ini}")
        message(FATAL_ERROR "build.ini not found: ${_ini}")
    endif()
    file(STRINGS "${_ini}" _lines)
    set(_value "")
    set(_in_build FALSE)
    foreach(_line IN LISTS _lines)
        if(_line MATCHES "^[ \t]*\\[build\\][ \t]*$")
            set(_in_build TRUE)
        elseif(_line MATCHES "^[ \t]*\\[")
            set(_in_build FALSE)
        elseif(_in_build AND _line MATCHES "^[ \t]*${key}[ \t]*=[ \t]*\"?([^\"#]+)\"?")
            string(STRIP "${CMAKE_MATCH_1}" _value)
        endif()
    endforeach()
    set(${out_var} "${_value}" PARENT_SCOPE)
endfunction()

if(NOT OMNI_RUNTIME_VERSION AND DEFINED ENV{OMNI_RUNTIME_VERSION} AND NOT "$ENV{OMNI_RUNTIME_VERSION}" STREQUAL "")
    set(OMNI_RUNTIME_VERSION "$ENV{OMNI_RUNTIME_VERSION}")
endif()
if(NOT OMNI_RUNTIME_VERSION AND DEFINED ENV{OmniOperatorJIT_Version} AND NOT "$ENV{OmniOperatorJIT_Version}" STREQUAL "")
    set(OMNI_RUNTIME_VERSION "$ENV{OmniOperatorJIT_Version}")
endif()
if(NOT OMNI_RUNTIME_VERSION)
    omni_read_build_ini(OmniOperatorJIT_Version OMNI_RUNTIME_VERSION)
endif()
if(NOT OMNI_PRODUCT_VERSION AND DEFINED ENV{OMNI_PRODUCT_VERSION} AND NOT "$ENV{OMNI_PRODUCT_VERSION}" STREQUAL "")
    set(OMNI_PRODUCT_VERSION "$ENV{OMNI_PRODUCT_VERSION}")
endif()
if(NOT OMNI_PRODUCT_VERSION AND DEFINED ENV{Product_Version} AND NOT "$ENV{Product_Version}" STREQUAL "")
    set(OMNI_PRODUCT_VERSION "$ENV{Product_Version}")
endif()
if(NOT OMNI_PRODUCT_VERSION)
    omni_read_build_ini(Product_Version OMNI_PRODUCT_VERSION)
endif()
if(NOT OMNI_RUNTIME_VERSION OR NOT OMNI_PRODUCT_VERSION)
    message(FATAL_ERROR "Product_Version or OmniOperatorJIT_Version missing in build.ini")
endif()
message(STATUS "OMNI_PRODUCT_VERSION ${OMNI_PRODUCT_VERSION}")
message(STATUS "OMNI_RUNTIME_VERSION ${OMNI_RUNTIME_VERSION}")

set(OS_ARCHITECTURES "${CMAKE_HOST_SYSTEM_PROCESSOR}")
set(OMNI_CODEGEN_SO boostkit-omniop-codegen-${OMNI_RUNTIME_VERSION}-${OS_ARCHITECTURES})
set(OMNI_OPERATOR_SO boostkit-omniop-operator-${OMNI_RUNTIME_VERSION}-${OS_ARCHITECTURES})
set(OMNI_RUNTIME_SO boostkit-omniop-runtime-${OMNI_RUNTIME_VERSION}-${OS_ARCHITECTURES})
set(OMNI_VECTOR_SO boostkit-omniop-vector-${OMNI_RUNTIME_VERSION}-${OS_ARCHITECTURES})
set(OMNI_READER_SO boostkit-omniop-reader-${OMNI_RUNTIME_VERSION}-${OS_ARCHITECTURES})

# configure cmake
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_COMPILER "g++")

# this is used to generate LLVM IR for jitting
set(IR_COMPILER "clang++-15")
message(STATUS "IR_COMPILER : ${IR_COMPILER}")

if (DEFINED COVERAGE)
    if (${COVERAGE} STREQUAL "ON")
        set(DEBUG_COMPILE_LEVEL "-O2 -fsanitize=address -fsanitize-recover=address,all -static-libasan")
        if (DEFINED ENABLE_DT AND ENABLE_DT STREQUAL "ON")
            set(DEBUG_COMPILE_LEVEL "-fsanitize=address -fsanitize-coverage=trace-pc")
        endif ()
    else ()
        set(DEBUG_COMPILE_LEVEL "-O0")
    endif ()
elseif(DEFINED TRACE)
    set(DEBUG_COMPILE_LEVEL "-O3 -s")
else ()
    set(DEBUG_COMPILE_LEVEL "-O0")
endif ()

find_program(CCACHE_FOUND ccache)
if (CCACHE_FOUND)
    set_property(GLOBAL PROPERTY RULE_LAUNCH_COMPILE ccache)
    set_property(GLOBAL PROPERTY RULE_LAUNCH_LINK ccache)
endif (CCACHE_FOUND)

find_package(re2 REQUIRED)
find_package(fmt REQUIRED)

option(SVEHTMISSES "Enable SVE hash aggregation miss optimization" ON)
message(STATUS "Option Enable SVEHTMISSES: ${SVEHTMISSES}")

set(IS_COVERAGE_BUILD FALSE)
if (DEFINED COVERAGE AND COVERAGE STREQUAL "ON")
    set(IS_COVERAGE_BUILD TRUE)
endif ()

if (IS_COVERAGE_BUILD)
    add_definitions(-DCOVERAGE)
endif ()
set(SIMD_COMPILE_LEVEL "-march=armv8-a+crc+sve -fpermissive")

# Compile SVE Join and HashAgg alongside their fallback paths; QueryConfig selects them per query.
# SVEHTMISSES: optimize SVE agg miss handling with known miss slots
# OMNI_SVEHT32_JOIN_KEY_REWRITE: convert eligible CAST(INT AS LONG) join keys back to INT
if (NOT IS_COVERAGE_BUILD)
    #add_definitions(-DOMNI_SVEHT32_JOIN_KEY_REWRITE)
    if (SVEHTMISSES)
        add_definitions(-DSVEHTMISSES)
    endif ()
endif ()

#-ffast-math
#-fopt-info-vec-optimized
set(CMAKE_CXX_FLAGS_DEBUG "${DEBUG_COMPILE_LEVEL} ${SIMD_COMPILE_LEVEL} -fno-var-tracking-assignments -pipe -g -Wall -fPIC -fno-omit-frame-pointer -fno-common -fno-stack-protector -ftest-coverage -fprofile-arcs")
if(CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "aarch64")
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 ${SIMD_COMPILE_LEVEL} -fno-var-tracking-assignments -pipe -Wall -Wtrampolines -D_FORTIFY_SOURCE=2 -fPIC -finline-functions -fstack-protector-strong -s -Wl,-z,noexecstack -Wl,-z,relro,-z,now")
else()
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 -fno-var-tracking-assignments -pipe -Wall -Wtrampolines -D_FORTIFY_SOURCE=2 -fPIC -finline-functions -fstack-protector-strong -s -Wl,-z,noexecstack -Wl,-z,relro,-z,now")
endif()
set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} -finline-limit=6000 --param inline-unit-growth=300")

if(ENABLE_COMPILE_TIME_REPORT)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -ftime-report")
endif()

set(CMAKE_VERBOSE_MAKEFILE OFF)

if (EXISTS $ENV{OMNI_HOME})
    set(CMAKE_INSTALL_PREFIX $ENV{OMNI_HOME}/lib)
else ()
    set(CMAKE_INSTALL_PREFIX /opt/lib)
endif ()

message(STATUS "Build by ${CMAKE_BUILD_TYPE}")
message(STATUS "OMNI_HOME is $ENV{OMNI_HOME}")
message(STATUS "JAVA_HOME is $ENV{JAVA_HOME}")

# clean all target
set(target_generated ${CMAKE_INSTALL_PREFIX}/lib${OMNI_VECTOR_SO}.so)
if(CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "aarch64")
    set(target_generated ${CMAKE_INSTALL_PREFIX}/lib${OMNI_RUNTIME_SO}.so
            ${CMAKE_INSTALL_PREFIX}/lib${OMNI_CODEGEN_SO}.so
            ${CMAKE_INSTALL_PREFIX}/ir
            ${CMAKE_INSTALL_PREFIX}/lib${OMNI_OPERATOR_SO}.so
            ${CMAKE_INSTALL_PREFIX}/lib${OMNI_READER_SO}.so
            )
endif ()
foreach (file ${target_generated})
    if (EXISTS ${file})
        file(REMOVE_RECURSE ${file})
        message(STATUS "Delete file or directory:${file}")
    endif ()
endforeach (file)

include_directories(SYSTEM core/src)
include_directories(SYSTEM core)
include_directories(${CMAKE_INSTALL_PREFIX}/lib/APL/include)

# compile library
add_subdirectory(core)

add_subdirectory(bindings/java/src/main/cpp EXCLUDE_FROM_ALL)


# options
option(DEBUG "Debug" OFF)
message(STATUS "Option DEBUG: ${DEBUG}")

option(TRACE "Trace" OFF)
message(STATUS "Option TRACE: ${TRACE}")

option(DEBUG_OPERATOR "Using for debug into native operator code" OFF)
message(STATUS "Option DEBUG_OPERATOR: ${DEBUG_OPERATOR}")

option(DEBUG_VECTOR "Using for debug into native vector code" OFF)
message(STATUS "Option DEBUG_VECTOR: ${DEBUG_VECTOR}")

option(DEBUG_LLVM "Using for debug into JIT and codegen code" OFF)
message(STATUS "Option DEBUG_LLVM: ${DEBUG_LLVM}")

option(DISABLE_JIT "Disable OmniJit to optimize operator" OFF)
message(STATUS "Option DISABLE_JIT: ${DISABLE_JIT}")

option(COVERAGE "Enable coverage to optimize operator" OFF)
message(STATUS "Option Enable COVERAGE: ${COVERAGE}")

option(ENABLE_DT "Enable DT" OFF)
message(STATUS "Option Enable DT: ${ENABLE_DT}")

option(ENABLE_BENCHMARK "Enable Benchmark" OFF)
message(STATUS "Option Enable Benchmark: ${ENABLE_BENCHMARK}")
