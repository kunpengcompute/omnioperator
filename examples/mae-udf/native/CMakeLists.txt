cmake_minimum_required(VERSION 3.16)
project(mae_udf LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Build the MAE UDF plugin in the target Linux Omni environment")
endif()

set(OMNI_HOME "$ENV{OMNI_HOME}" CACHE PATH "Matching Omni installation")
set(OMNI_OPERATOR_HOME "${CMAKE_CURRENT_SOURCE_DIR}/../../.." CACHE PATH "Matching OmniOperator source tree")
set(OMNI_DEPENDENCY_INCLUDE_DIRS "" CACHE STRING "Additional include directories required by the deployed Omni SDK")
find_path(OMNI_INCLUDE_DIR vectorization/VectorFunction.h
    PATHS "${OMNI_HOME}/lib/include" "${OMNI_OPERATOR_HOME}/core/src" NO_DEFAULT_PATH)
if(NOT OMNI_INCLUDE_DIR)
    message(FATAL_ERROR "Set OMNI_HOME or OMNI_OPERATOR_HOME to matching Omni headers")
endif()

foreach(component vector codegen operator)
    string(TOUPPER "${component}" upper)
    find_library(OMNI_${upper}_LIBRARY NAMES "boostkit-omniop-${component}"
        PATHS "${OMNI_HOME}/lib" NO_DEFAULT_PATH)
    if(NOT OMNI_${upper}_LIBRARY)
        message(FATAL_ERROR "Set OMNI_${upper}_LIBRARY to the exact matching libboostkit-omniop-${component}-*.so")
    endif()
endforeach()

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
target_include_directories(mae_udf PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include" "${OMNI_INCLUDE_DIR}" ${OMNI_DEPENDENCY_INCLUDE_DIRS})
target_link_libraries(mae_udf PRIVATE Threads::Threads
    "${OMNI_VECTOR_LIBRARY}" "${OMNI_CODEGEN_LIBRARY}" "${OMNI_OPERATOR_LIBRARY}")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
    target_compile_options(mae_udf PRIVATE -march=armv8-a+crc)
endif()
set_target_properties(mae_udf PROPERTIES
    BUILD_RPATH "${OMNI_HOME}/lib" INSTALL_RPATH "${OMNI_HOME}/lib")
