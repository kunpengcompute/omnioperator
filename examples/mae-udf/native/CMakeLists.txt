cmake_minimum_required(VERSION 3.16)
project(mae_udf LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Build the MAE UDF plugin in the target Linux Omni environment")
endif()

set(OMNI_HOME "$ENV{OMNI_HOME}" CACHE PATH "Matching Omni installation")
set(OMNI_DEPENDENCY_INCLUDE_DIRS "" CACHE STRING "Additional include directories required by the deployed Omni SDK")
if(OMNI_HOME STREQUAL "" OR NOT IS_DIRECTORY "${OMNI_HOME}/lib")
    message(FATAL_ERROR "Set OMNI_HOME to an Omni SDK installation containing lib/: '${OMNI_HOME}'")
endif()

set(sdk_lib_dir "${OMNI_HOME}/lib")
set(sdk_include_dir "${sdk_lib_dir}/include")
foreach(header vectorization/VectorFunction.h vector/row_vector.h type/string_ref.h)
    if(NOT EXISTS "${sdk_include_dir}/${header}")
        message(FATAL_ERROR "Missing Omni SDK header: ${sdk_include_dir}/${header}")
    endif()
endforeach()

string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" sdk_arch)
if(sdk_arch MATCHES "^(aarch64|arm64)$")
    set(sdk_arch aarch64)
    set(elf_machine b700)
elseif(sdk_arch MATCHES "^(x86_64|amd64)$")
    set(sdk_arch x86_64)
    set(elf_machine 3e00)
else()
    message(FATAL_ERROR "Unsupported Omni SDK target architecture: ${CMAKE_SYSTEM_PROCESSOR}")
endif()

foreach(component vector codegen operator)
    set(pattern "${sdk_lib_dir}/libboostkit-omniop-${component}-*-${sdk_arch}.so")
    file(GLOB candidates CONFIGURE_DEPENDS "${pattern}")
    list(LENGTH candidates candidate_count)
    if(candidate_count EQUAL 0)
        message(FATAL_ERROR "Missing Omni SDK ${component} library for ${sdk_arch}. Expected ${pattern}")
    elseif(NOT candidate_count EQUAL 1)
        message(FATAL_ERROR "Multiple Omni SDK ${component} libraries for ${sdk_arch}: ${candidates}. Use an OMNI_HOME with one version.")
    endif()
    list(GET candidates 0 library)
    get_filename_component(filename "${library}" NAME)
    get_filename_component(real_library "${library}" REALPATH)
    get_filename_component(real_filename "${real_library}" NAME)
    if(NOT filename MATCHES "^libboostkit-omniop-${component}-([0-9][0-9A-Za-z._-]*)-${sdk_arch}\\.so$")
        message(FATAL_ERROR "Cannot determine the Omni SDK version from ${filename}")
    endif()
    set(version "${CMAKE_MATCH_1}")
    if(NOT real_filename STREQUAL filename)
        message(FATAL_ERROR "Omni SDK library ${filename} resolves to a differently named library: ${real_library}")
    endif()
    if(DEFINED sdk_version AND NOT version STREQUAL sdk_version)
        message(FATAL_ERROR "Mixed Omni SDK versions: vector is ${sdk_version}, ${component} is ${version} (${library})")
    endif()
    set(sdk_version "${version}")
    # ELF64 little-endian, ET_DYN and the expected e_machine, irrespective of the filename.
    file(READ "${library}" elf_header LIMIT 20 HEX)
    string(LENGTH "${elf_header}" elf_header_length)
    if(NOT elf_header_length EQUAL 40 OR NOT elf_header MATCHES "^7f454c460201[0-9a-f]*0300${elf_machine}$")
        message(FATAL_ERROR "Expected a Linux ELF64 ${sdk_arch} shared library: ${library}")
    endif()
    list(APPEND sdk_libraries "${library}")
endforeach()
message(STATUS "Omni SDK ${sdk_version} (${sdk_arch}): ${sdk_lib_dir}")

if(sdk_arch STREQUAL "aarch64")
    # Stage older SDK headers so relative includes also see the corrected header.
    set(string_ref "type/string_ref.h")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${sdk_include_dir}/${string_ref}")
    file(READ "${sdk_include_dir}/${string_ref}" original_header)
    set(patched_header "${original_header}")
    foreach(pointer leftData rightData)
        string(REGEX REPLACE "vld1q_u8\\([ \t]*${pointer}[ \t]*\\+[ \t]*i[ \t]*\\)"
            "vld1q_u8(reinterpret_cast<const uint8_t*>(${pointer} + i))" patched_header "${patched_header}")
    endforeach()
    if(NOT patched_header STREQUAL original_header)
        file(GLOB_RECURSE sdk_headers FOLLOW_SYMLINKS LIST_DIRECTORIES false CONFIGURE_DEPENDS
            RELATIVE "${sdk_include_dir}" "${sdk_include_dir}/*")
        string(SHA256 sdk_layout "${sdk_include_dir};${sdk_headers}")
        set(local_include_dir "${CMAKE_CURRENT_BINARY_DIR}/sdk-headers/${sdk_layout}")
        foreach(header IN LISTS sdk_headers)
            if(NOT header STREQUAL string_ref)
                configure_file("${sdk_include_dir}/${header}" "${local_include_dir}/${header}" COPYONLY)
            endif()
        endforeach()
        set(local_header "${local_include_dir}/${string_ref}")
        set(previous_header "")
        if(EXISTS "${local_header}")
            file(READ "${local_header}" previous_header)
        endif()
        if(NOT patched_header STREQUAL previous_header)
            file(WRITE "${local_header}" "${patched_header}")
        endif()
        message(STATUS "Using local AArch64 NEON compatibility header: ${local_header}")
        set(sdk_include_dir "${local_include_dir}")
    endif()
endif()

find_package(Threads REQUIRED)
add_library(mae_udf SHARED
    src/RegisterMaeUdfs.cpp
    src/MaeUdfAdapter.cpp
    src/UDFCalcImeisvType.cpp
    src/UDFExtractGNodeBSigUTCTime.cpp
    src/UDFExtractTacFromIMEISV.cpp
    src/UDFGenCGIStr.cpp
    src/UDFGenCgi.cpp
    src/UDFGenNeId.cpp
    src/UDFGenNrCellKey.cpp
    src/UDFGetChangeMrCnt.cpp
    src/UDFGetChangeAbnormalMrCnt.cpp
    src/UDFGetModifyMrCnt.cpp
    src/UDFGetModifyAbnormalMrCnt.cpp
    src/UDFShardByLonLat.cpp
    src/UDFSortNbMrList.cpp
    src/UDFTranferDRsrp.cpp
    src/UDFTranferDRsrq.cpp
    src/UDFTranferDSinr.cpp
)
target_include_directories(mae_udf PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include" "${sdk_include_dir}" ${OMNI_DEPENDENCY_INCLUDE_DIRS})
target_link_libraries(mae_udf PRIVATE Threads::Threads ${sdk_libraries})
if(sdk_arch STREQUAL "aarch64")
    target_compile_options(mae_udf PRIVATE -march=armv8-a+crc)
endif()
set_target_properties(mae_udf PROPERTIES
    BUILD_RPATH "${sdk_lib_dir}" INSTALL_RPATH "${sdk_lib_dir}")
