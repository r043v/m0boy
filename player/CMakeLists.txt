# libm0boy_player: every machine that loads a ROM at run time, behind one loop.
include(${PROJECT_SOURCE_DIR}/cmake/machines.cmake)
set(M0_PC ${PROJECT_SOURCE_DIR}/targets/consoles/pc)
set(isolated "")

# m0boy_player_machine(<name> DESCRIPTORS <d>... [ADAPTER <file>] [MACHINES <m0boy_machine names>...]
#                      [SOURCES ...] [INCLUDES ...] [DEFINES ...])
# compiles the adapter (machines/<name>.c) with its runtime and links them into
# one object where only the descriptors stay global.
function(m0boy_player_machine name)
  cmake_parse_arguments(P "" "ADAPTER" "DESCRIPTORS;MACHINES;DEFINES;SOURCES;INCLUDES" ${ARGN})
  if(NOT P_ADAPTER)
    set(P_ADAPTER machines/${name}.c)
  endif()
  add_library(m0play_${name} OBJECT ${P_ADAPTER} ${P_SOURCES})
  foreach(machine IN LISTS P_MACHINES)
    m0boy_machine(m0play_${name} ${machine})
  endforeach()
  target_include_directories(m0play_${name} PRIVATE include ${P_INCLUDES})
  target_compile_definitions(m0play_${name} PRIVATE ${P_DEFINES})
  # objcopy cannot localise symbols inside LTO bytecode
  set_target_properties(m0play_${name} PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)
  target_compile_options(m0play_${name} PRIVATE -fno-lto)
  set(object ${CMAKE_CURRENT_BINARY_DIR}/m0play_${name}.o)
  list(TRANSFORM P_DESCRIPTORS PREPEND --keep-global-symbol=m0_machine_ OUTPUT_VARIABLE keep)
  add_custom_command(OUTPUT ${object}
    COMMAND ${CMAKE_LINKER} -r $<TARGET_OBJECTS:m0play_${name}> -o ${object}
    COMMAND ${CMAKE_OBJCOPY} ${keep} ${object}
    DEPENDS $<TARGET_OBJECTS:m0play_${name}> m0play_${name}
    COMMAND_EXPAND_LISTS VERBATIM)
  set(isolated ${isolated} ${object} PARENT_SCOPE)
endfunction()

m0boy_player_machine(nes DESCRIPTORS nes MACHINES nes DEFINES NES_PPU_REFERENCE M0_NO_INPUT_PROBE)
m0boy_player_machine(pce DESCRIPTORS pce MACHINES pce DEFINES M0_NO_INPUT_PROBE
  SOURCES ${PROJECT_SOURCE_DIR}/targets/pce/runtime/pce.c) # the bus (a tracing host includes it instead)
m0boy_player_machine(ngp DESCRIPTORS ngp MACHINES ngp)
m0boy_player_machine(sega8 DESCRIPTORS gg sms MACHINES gamegear z80)
m0boy_player_machine(sg1000 DESCRIPTORS sg1000 MACHINES sg1000 z80)
m0boy_player_machine(msx DESCRIPTORS msx ADAPTER machines/sg1000.c MACHINES msx z80)
m0boy_player_machine(snes DESCRIPTORS snes MACHINES snes)
m0boy_player_machine(ws DESCRIPTORS ws MACHINES wonderswan)
m0boy_player_machine(md DESCRIPTORS md MACHINES megadrive DEFINES MD_ROM_EXTERNAL)
set(M0_NG ${PROJECT_SOURCE_DIR}/targets/neogeo/runtime)
set(M0_MD ${PROJECT_SOURCE_DIR}/targets/megadrive/runtime)
m0boy_player_machine(neogeo DESCRIPTORS neogeo MACHINES z80
  SOURCES ${M0_NG}/neogeo.c ${M0_NG}/neogeo_audio.c ${M0_NG}/neogeo_bios_hle.c ${M0_NG}/neogeo_m68k.c
    ${M0_NG}/neogeo_rom.c ${M0_MD}/md_ym2612.c
  INCLUDES ${M0_NG} ${PROJECT_SOURCE_DIR}/targets/m68k/runtime ${M0_MD} ${PROJECT_SOURCE_DIR}/targets/sg1000/runtime)

# The Game Boy runtime is built for one cartridge shape at a time: one isolated
# machine per shape, and a generated table to pick one from the ROM header.
include(${PROJECT_SOURCE_DIR}/cmake/gb_variants.cmake)
set(M0_GB ${PROJECT_SOURCE_DIR}/targets/meta/runtime)
set(gb_declarations "")
set(gb_rows "")
set(v 0)
foreach(shape IN LISTS M0BOY_GB_SHAPES)
  string(REPLACE ":" ";" kv "${shape}")
  list(GET kv 0 mbc)
  list(GET kv 1 eram)
  set(cfg ${CMAKE_CURRENT_BINARY_DIR}/gb${v})
  m0boy_gb_config(${cfg}/gbl_config.h ${mbc} ${eram} 1)
  m0boy_player_machine(gb${v} DESCRIPTORS gb${v} ADAPTER machines/gb.c
    SOURCES ${M0_GB}/gbl_core.c ${M0_GB}/gbl_cpu.c ${M0_GB}/gbl_ppu.c ${M0_GB}/gbl_apu.c ${M0_GB}/gbl_boot_hle.c
    INCLUDES ${cfg} ${M0_GB} ${PROJECT_SOURCE_DIR}/targets/common/runtime
    DEFINES M0_GB_NAME=m0_machine_gb${v} M0_ROM_EXTERNAL M0_NO_INPUT_PROBE)
  string(APPEND gb_declarations "extern const M0Machine m0_machine_gb${v};\n")
  string(APPEND gb_rows "    {${mbc}, ${eram}, &m0_machine_gb${v}},\n")
  math(EXPR v "${v} + 1")
endforeach()
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/gb_shapes.h CONTENT
"${gb_declarations}static const struct { unsigned mbc; uint32_t eram; const M0Machine *machine; } gb_shapes[] = {
${gb_rows}};
")

add_library(m0boy_player STATIC play.c ${M0_PC}/pc_frontend.c ${isolated})
target_include_directories(m0boy_player PUBLIC include PRIVATE ${M0_PC} ${M0_GB} ${CMAKE_CURRENT_BINARY_DIR})
find_package(LibArchive REQUIRED)
find_package(ZLIB REQUIRED)
target_link_libraries(m0boy_player PUBLIC SDL2::SDL2 LibArchive::LibArchive ZLIB::ZLIB)
