# Native GP32 project written by m0recomp from a deepeel code map.
cmake_minimum_required(VERSION 3.16)
project(m0boy_gp32_native C CXX)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
include("${CMAKE_CURRENT_SOURCE_DIR}/gp32_port.cmake" OPTIONAL)
option(M0_ARM_PORT "True-port clock: no translated cycle counting; waits advance to events" OFF)
set(port_arg)
if(M0_ARM_PORT)
    set(port_arg "--port")
endif()

set(gen "${CMAKE_CURRENT_SOURCE_DIR}/recompiler")
set(driver "${CMAKE_CURRENT_SOURCE_DIR}/gp32/runtime/emit_handlers.cpp")
set(app "${CMAKE_CURRENT_SOURCE_DIR}/app")
set(aot "${CMAKE_CURRENT_BINARY_DIR}/aot/app_aot.c")
# Replace app/app.code and app/app.image.bin (a longer exploration) and
# configure again to recompile.
file(GLOB emitter_headers CONFIGURE_DEPENDS "${gen}/src/cpu/armv4t/*.h")
set(inputs "${app}/app.code" "${app}/app.image.bin"
    "${driver}" "${gen}/src/system/gp32_aot.cpp" "${gen}/src/patterns/loop.cpp" "${gen}/src/system/gp32_aot_templates.inc"
    ${emitter_headers} "${gen}/include/m0boy/gp32_aot.h" "${gen}/include/m0boy/pattern_loop.h" "${gen}/include/m0boy/patterns.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/common/runtime/armv4t_arm.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/common/runtime/armv4t_thumb.h")
set(stale FALSE)
foreach(input ${inputs})
    if("${input}" IS_NEWER_THAN "${aot}")
        set(stale TRUE)
    endif()
endforeach()
if(stale)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/aot")
    unset(result CACHE)
    try_run(result compiled "${CMAKE_CURRENT_BINARY_DIR}/generator"
        SOURCES "${driver}" "${gen}/src/system/gp32_aot.cpp" "${gen}/src/patterns/loop.cpp"
        CMAKE_FLAGS "-DINCLUDE_DIRECTORIES:STRING=${gen}/src;${gen}/include;${CMAKE_CURRENT_SOURCE_DIR}/common/runtime"
        CXX_STANDARD 17 COMPILE_OUTPUT_VARIABLE diagnostics RUN_OUTPUT_VARIABLE output
        ARGS "${app}/app.code" "${app}/app.image.bin" "${aot}" ${port_arg})
    if(NOT compiled OR NOT "${result}" STREQUAL "0")
        file(REMOVE "${aot}")
        message(FATAL_ERROR "GP32 recompilation failed\n${diagnostics}\n${output}")
    endif()
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${inputs})

set(M0_GP32_AOT "${aot}" CACHE FILEPATH "Recompiled application" FORCE)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_subdirectory(gp32/runtime runtime)
