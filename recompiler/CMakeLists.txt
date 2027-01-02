# Source CPU, source system and output backend are independent build layers.
add_library(m0boy_common INTERFACE)
target_include_directories(m0boy_common INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../targets/common/runtime)
find_package(ZLIB REQUIRED)
add_library(m0boy_rom_storage STATIC src/rom_storage.cpp)
target_link_libraries(m0boy_rom_storage PUBLIC m0boy_common ZLIB::ZLIB)
set_target_properties(m0boy_rom_storage PROPERTIES POSITION_INDEPENDENT_CODE ON)

# No Nintendo header or mapper dependency in the CPU decoder.
add_library(m0boy_cpu_sm83 STATIC src/cpu/sm83/sm83.cpp)
target_link_libraries(m0boy_cpu_sm83 PUBLIC m0boy_common)
set_target_properties(m0boy_cpu_sm83 PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(m0boy_cpu_z80 STATIC src/cpu/z80/decoder.cpp)
target_link_libraries(m0boy_cpu_z80 PUBLIC m0boy_common)
set_target_properties(m0boy_cpu_z80 PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(m0boy_cpu_6502 STATIC src/cpu/m6502/decoder.cpp)
target_link_libraries(m0boy_cpu_6502 PUBLIC m0boy_common)
set_target_properties(m0boy_cpu_6502 PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(m0boy_cpu_huc6280 STATIC src/cpu/huc6280/decoder.cpp)
target_link_libraries(m0boy_cpu_huc6280 PUBLIC m0boy_cpu_6502)
set_target_properties(m0boy_cpu_huc6280 PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(m0boy_cpu_m0plus STATIC src/cpu/m0plus/decoder.cpp)
target_link_libraries(m0boy_cpu_m0plus PUBLIC m0boy_common)
set_target_properties(m0boy_cpu_m0plus PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(m0boy_cpu_x86 STATIC src/cpu/x86/decoder.cpp)
target_link_libraries(m0boy_cpu_x86 PUBLIC m0boy_common)
set_target_properties(m0boy_cpu_x86 PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(m0boy_frontends STATIC
    src/system.cpp
    src/system/gp32/cartridge.cpp
    src/system/saturn/cartridge.cpp
    src/system/neogeo/generator.cpp
    src/cpu/m68k/emitter.cpp
    src/system/gameboy/rom.cpp
    src/system/gameboy/frontend.cpp
    src/system/sg1000/cartridge.cpp
    src/system/pico8/cartridge.cpp
    src/system/nes/cartridge.cpp
    src/system/pce/cartridge.cpp
    src/system/megadrive/cartridge.cpp
    src/system/vectrex/cartridge.cpp
    src/system/snes/cartridge.cpp
    src/system/ngp/cartridge.cpp
    src/system/ngp/generator.cpp
    src/system/ngp/emitter.cpp
    src/system/wonderswan/cartridge.cpp
    src/system/wonderswan/generator.cpp
    src/system/wonderswan/emitter.cpp
    src/system/dos/cartridge.cpp
    src/system/dos/generator.cpp
    src/system/dos/emitter.cpp
    src/system/m0plus/firmware.cpp
    src/system/m0plus/generator.cpp
)
target_link_libraries(m0boy_frontends PUBLIC m0boy_common m0boy_cpu_x86 PRIVATE m0boy_saturn_runtime m0boy_neogeo_rom)
set_target_properties(m0boy_frontends PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Game Boy emitter and the console front ends.
add_library(m0recomp_core STATIC
    src/system/console_project.cpp
    src/system/gp32_aot.cpp
    src/system/gba_aot.cpp
    src/system/gba/generator.cpp
    src/system/sg1000/generator.cpp
    src/system/sg1000/emitter.cpp
    src/cpu/z80/translate.cpp
    src/cpu/z80/ram_code.cpp
    src/system/pico8/generator.cpp
    src/cpu/m6502/translator.cpp
    src/cpu/m6502/patterns.cpp
    src/patterns/loop.cpp
    src/system/nes/emitter.cpp
    src/system/nes/generator.cpp
    src/system/pce/generator.cpp
    src/system/pce/emitter.cpp
    src/system/snes/generator.cpp
    src/system/snes/emitter.cpp
    src/system/snes/spx_emitter.cpp
    src/system/megadrive/generator.cpp
    src/system/neogeo/z80_emitter.cpp
    src/system/vectrex/emitter.cpp
    src/system/vectrex/generator.cpp
    src/codegen/register_ir.cpp
    src/codegen/meta_emitter.cpp
    src/codegen/deepeel_png.cpp
    src/target_info.cpp) # m0recomp_core sources end
target_link_libraries(m0recomp_core PUBLIC m0boy_frontends m0boy_cpu_sm83 m0boy_cpu_z80 m0boy_z80_runtime m0boy_rom_storage)
# the front ends write their projects through console_project.cpp: a cycle between static libraries, which CMake repeats at link
target_link_libraries(m0boy_frontends PRIVATE m0recomp_core)

target_include_directories(m0recomp_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
        # the SM83 cycle table shared with the runtime (gbl_cycles.h)
        ${CMAKE_CURRENT_SOURCE_DIR}/../targets/meta/runtime)
# Versions of the consoles of the META edition, one file each: the META's
# in targets/meta/VERSION (the one source for the repository and the release
# archive), the Pokitto's in targets/consoles/pokitto/VERSION.  The meta
# emitter stamps the target console's into gbl_config.h so a firmware records
# which m0recomp produced it; compile.sh and tools/meta-compiler read it back
# from firmware.bin and compare it with `m0recomp --meta-version` or
# `m0recomp --pokitto-version`.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../targets/consoles/espboy/VERSION" M0RECOMP_ESPBOY_VERSION LIMIT_COUNT 1)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../targets/meta/VERSION" M0RECOMP_META_VERSION LIMIT_COUNT 1)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../targets/consoles/pokitto/VERSION" M0RECOMP_POKITTO_VERSION LIMIT_COUNT 1)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../targets/consoles/pc/VERSION" M0RECOMP_PC_VERSION LIMIT_COUNT 1)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../targets/consoles/odroid/VERSION" M0RECOMP_ODROID_VERSION LIMIT_COUNT 1)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../targets/consoles/aka/VERSION" M0RECOMP_AKA_VERSION LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/../targets/meta/VERSION"
    "${CMAKE_CURRENT_SOURCE_DIR}/../targets/consoles/pokitto/VERSION"
    "${CMAKE_CURRENT_SOURCE_DIR}/../targets/consoles/espboy/VERSION"
    "${CMAKE_CURRENT_SOURCE_DIR}/../targets/consoles/pc/VERSION"
    "${CMAKE_CURRENT_SOURCE_DIR}/../targets/consoles/odroid/VERSION"
    "${CMAKE_CURRENT_SOURCE_DIR}/../targets/consoles/aka/VERSION")
target_compile_definitions(m0recomp_core PRIVATE
    M0RECOMP_VERSION="${PROJECT_VERSION}"
    M0RECOMP_META_VERSION="${M0RECOMP_META_VERSION}"
    M0RECOMP_POKITTO_VERSION="${M0RECOMP_POKITTO_VERSION}"
    M0RECOMP_ESPBOY_VERSION="${M0RECOMP_ESPBOY_VERSION}"
    M0RECOMP_PC_VERSION="${M0RECOMP_PC_VERSION}"
    M0RECOMP_ODROID_VERSION="${M0RECOMP_ODROID_VERSION}"
    M0RECOMP_AKA_VERSION="${M0RECOMP_AKA_VERSION}"
)

set_property(TARGET m0recomp_core PROPERTY POSITION_INDEPENDENT_CODE ON) # also linked into shared libraries
# m0recomp is the system-neutral entry point, used by compile.sh, the Node
# frontend and the generated-project tests.
# libm0recomp: the whole command line as m0recomp_main() (include/m0boy/m0recomp.h)
set(_targets_cpp "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_targets_data.cpp")
file(GLOB_RECURSE _target_files CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../targets/*")
list(FILTER _target_files EXCLUDE REGEX "__pycache__")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/gp32_sources.cmake")
list(TRANSFORM M0BOY_GP32_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/../" OUTPUT_VARIABLE _gp32_files)
list(JOIN M0BOY_GP32_SOURCES "\",\n    \"" _gp32_names)
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/m0boy_gp32_sources.h"
     CONTENT "static const char *const M0BOY_GP32_SOURCES[] = {\n    \"@_gp32_names@\"};\n" @ONLY)
add_custom_command(OUTPUT "${_targets_cpp}"
  COMMAND ${CMAKE_COMMAND} "-DROOT=${CMAKE_CURRENT_SOURCE_DIR}/.." "-DOUT=${_targets_cpp}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_targets.cmake"
  DEPENDS ${_gp32_files} ${_target_files} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_targets.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/gp32_sources.cmake"
  VERBATIM)
add_library(m0recomp_lib STATIC src/main.cpp src/embedded_targets.cpp src/proc.cpp "${_targets_cpp}")
# cmake/optimise.cmake (LTO, PGO) and the one-command PGO build travel with every generated host project
get_filename_component(_optimise "${CMAKE_CURRENT_SOURCE_DIR}/../cmake/optimise.cmake" ABSOLUTE)
get_filename_component(_pgo_project "${CMAKE_CURRENT_SOURCE_DIR}/../cmake/pgo-project.cmake" ABSOLUTE)
file(READ "${_optimise}" _optimise_text)
file(READ "${_pgo_project}" _pgo_text)
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/m0boy_optimise_cmake.h"
     CONTENT "static const char M0BOY_OPTIMISE_CMAKE[] = R\"M0OPT(@_optimise_text@)M0OPT\";\nstatic const char M0BOY_PGO_CMAKE[] = R\"M0OPT(@_pgo_text@)M0OPT\";\n" @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_pgo_project}")
target_include_directories(m0recomp_lib PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
set_target_properties(m0recomp_lib PROPERTIES OUTPUT_NAME m0recomp POSITION_INDEPENDENT_CODE ON)
target_include_directories(m0recomp_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(m0recomp_lib PUBLIC m0recomp_core m0boy_cpu_z80 m0boy_cpu_6502 m0boy_cpu_huc6280 m0boy_cpu_m0plus PRIVATE m0boy_saturn_runtime ZLIB::ZLIB)
add_executable(m0recomp src/m0recomp_cli.cpp)
target_link_libraries(m0recomp PRIVATE m0recomp_lib)
target_compile_definitions(m0recomp_lib PRIVATE
    M0RECOMP_DEFAULT_META_DIR="${PROJECT_SOURCE_DIR}/targets/meta"
    M0RECOMP_VERSION="${PROJECT_VERSION}"
    M0RECOMP_META_VERSION="${M0RECOMP_META_VERSION}"
    M0RECOMP_POKITTO_VERSION="${M0RECOMP_POKITTO_VERSION}"
    M0RECOMP_ESPBOY_VERSION="${M0RECOMP_ESPBOY_VERSION}"
    M0RECOMP_PC_VERSION="${M0RECOMP_PC_VERSION}"
    M0RECOMP_ODROID_VERSION="${M0RECOMP_ODROID_VERSION}"
    M0RECOMP_AKA_VERSION="${M0RECOMP_AKA_VERSION}")

# m0boy/build.h: ROM + coverage -> project -> binary and archives
add_library(m0recomp_build STATIC src/build.cpp src/direct_build.cpp)
set_target_properties(m0recomp_build PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(m0recomp_build PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(m0recomp_build PUBLIC m0recomp_lib PRIVATE ZLIB::ZLIB)

# m0boy: the one-argument front end (ROM [target] -> release + source archive)
add_executable(m0boy src/m0boy_main.cpp)
target_link_libraries(m0boy PRIVATE m0recomp_build)
# PICO-8, own chain (no femto8): lexer, parser, scopes, representation and C
add_library(m0boy_p8n STATIC src/system/pico8/p8_lex.c src/system/pico8/p8_parse.c
    src/system/pico8/p8_scope.c src/system/pico8/p8_ir.c src/system/pico8/p8_ir_print.c
    src/system/pico8/p8_emit.c src/system/pico8/p8_text.c src/system/pico8/p8_png.c
    src/system/pico8/p8_code.c src/system/pico8/p8_api.c src/system/pico8/p8n_run.c)
target_link_libraries(m0boy_p8n PRIVATE ZLIB::ZLIB)
target_include_directories(m0boy_p8n PRIVATE ${PROJECT_SOURCE_DIR}/targets/pico8/runtime)
target_compile_definitions(m0boy_p8n PRIVATE _GNU_SOURCE)
add_executable(p8n src/system/pico8/p8n_main.c)
target_link_libraries(p8n PRIVATE m0boy_p8n)

# PICO-8: the cartridge reader and the Lua 5.2 (PICO-8 flavour, fix32 numbers)
# compiler of femto8 do the front end on the PC; the generated C needs none of
# it.  femto8 stays a separate checkout (FEMTO8_DIR).
set(FEMTO8_DIR "${PROJECT_SOURCE_DIR}/../femto8" CACHE PATH "femto8 checkout (PICO-8 front end)")
if(EXISTS "${FEMTO8_DIR}/src/lua/lparser.c")
    file(GLOB P8_LUA_SOURCES "${FEMTO8_DIR}/src/lua/*.c")
    list(FILTER P8_LUA_SOURCES EXCLUDE REGEX "ltests\\.c$")
    add_library(m0boy_p8_femto8 STATIC ${P8_LUA_SOURCES}
        ${FEMTO8_DIR}/src/p8_parser.c ${FEMTO8_DIR}/src/strtcpy.c
        ${FEMTO8_DIR}/src/lodepng/lodepng.c
        ${FEMTO8_DIR}/src/lexaloffle/p8_compress.c ${FEMTO8_DIR}/src/lexaloffle/pxa_compress_snippets.c)
    target_include_directories(m0boy_p8_femto8 PUBLIC ${FEMTO8_DIR}/src ${FEMTO8_DIR}/src/lua ${FEMTO8_DIR}/src/data
        ${FEMTO8_DIR}/src/lodepng ${FEMTO8_DIR}/src/lexaloffle)
    target_compile_definitions(m0boy_p8_femto8 PRIVATE $<$<NOT:$<BOOL:${WIN32}>>:LUA_USE_POSIX> LODEPNG_NO_COMPILE_ENCODER LODEPNG_NO_COMPILE_DISK
        LODEPNG_NO_COMPILE_ANCILLARY_CHUNKS LODEPNG_NO_COLOR_CONVERT _GNU_SOURCE)
    target_compile_options(m0boy_p8_femto8 PRIVATE -w)
    find_package(SDL2 REQUIRED) # p8_emu.h includes SDL.h; nothing of it is linked or run
    target_include_directories(m0boy_p8_femto8 PRIVATE ${SDL2_INCLUDE_DIRS})
    set_target_properties(m0boy_p8_femto8 PROPERTIES POSITION_INDEPENDENT_CODE ON)
    # the compiler itself (p8c_main), used by the p8c tool and by m0recomp
    add_library(m0boy_p8c STATIC src/system/pico8/p8c.c src/system/pico8/p8_text.c
        src/system/pico8/p8_png.c src/system/pico8/p8_code.c)
    target_link_libraries(m0boy_p8c PUBLIC m0boy_p8_femto8 m PRIVATE ZLIB::ZLIB)
    target_compile_definitions(m0boy_p8c PRIVATE $<$<NOT:$<BOOL:${WIN32}>>:LUA_USE_POSIX> LODEPNG_NO_COLOR_CONVERT)
    target_include_directories(m0boy_p8c PRIVATE ${PROJECT_SOURCE_DIR}/targets/pico8/runtime ${FEMTO8_DIR}/src/data)
    set_target_properties(m0boy_p8c PROPERTIES POSITION_INDEPENDENT_CODE ON)
    add_executable(p8c src/system/pico8/p8c_main.c)
    target_link_libraries(p8c PRIVATE m0boy_p8c)
endif()

# m0recomp_core compiles PICO-8 projects with p8n, and with p8c when femto8 is there
target_link_libraries(m0recomp_core PUBLIC m0boy_p8n)
if(TARGET m0boy_p8c)
    target_link_libraries(m0recomp_core PUBLIC m0boy_p8c)
    target_compile_definitions(m0recomp_core PRIVATE M0BOY_PICO8=1)
endif()
