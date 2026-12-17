# Folly's exception tracer interposes __cxa_throw and looks up libstdc++ with RTLD_NEXT.
# Omit the interposer from prebuilt static archives so throwing does not depend on DSO load order.
get_target_property(folly_configs Folly::folly IMPORTED_CONFIGURATIONS)
set(folly_locations IMPORTED_LOCATION)
if(folly_configs)
    foreach(config IN LISTS folly_configs)
        list(APPEND folly_locations "IMPORTED_LOCATION_${config}")
    endforeach()
endif()

foreach(location IN LISTS folly_locations)
    get_target_property(folly_archive Folly::folly "${location}")
    if(NOT folly_archive MATCHES "\\.a$")
        continue()
    endif()

    execute_process(COMMAND "${CMAKE_AR}" t "${folly_archive}"
        RESULT_VARIABLE result OUTPUT_VARIABLE members)
    if(NOT result STREQUAL "0")
        message(FATAL_ERROR "Failed to list members of ${folly_archive}")
    endif()
    if(NOT members MATCHES "(^|\n)ExceptionTracerLib\\.cpp\\.o(\n|$)")
        continue()
    endif()

    # Keep the archive name for the reader's --exclude-libs rule and preserve the installed original.
    set(filtered_archive "${CMAKE_CURRENT_BINARY_DIR}/folly/${location}/libfolly.a")
    configure_file("${folly_archive}" "${filtered_archive}" COPYONLY)
    execute_process(COMMAND "${CMAKE_AR}" d "${filtered_archive}" ExceptionTracerLib.cpp.o
        RESULT_VARIABLE result)
    if(NOT result STREQUAL "0")
        message(FATAL_ERROR "Failed to remove the exception interposer from ${filtered_archive}")
    endif()
    set_property(TARGET Folly::folly PROPERTY "${location}" "${filtered_archive}")
    message(STATUS "Folly exception interposer removed from ${location}")
endforeach()
