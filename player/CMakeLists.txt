# libm0boy_player: every machine that loads a ROM at run time, behind one loop.
include(${PROJECT_SOURCE_DIR}/cmake/machines.cmake)
set(M0_PC ${PROJECT_SOURCE_DIR}/targets/consoles/pc)
set(isolated "")

# m0boy_player_machine(<name> <descriptors>... MACHINES <m0boy_machine names>... [DEFINES ...])
# compiles the adapter machines/<name>.c with its runtime and links them into one
# object where only the descriptors stay global.
function(m0boy_player_machine name)
  cmake_parse_arguments(P "" "" "DESCRIPTORS;MACHINES;DEFINES;SOURCES" ${ARGN})
  add_library(m0play_${name} OBJECT machines/${name}.c ${P_SOURCES})
  foreach(machine IN LISTS P_MACHINES)
    m0boy_machine(m0play_${name} ${machine})
  endforeach()
  target_include_directories(m0play_${name} PRIVATE include)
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

add_library(m0boy_player STATIC play.c ${M0_PC}/pc_frontend.c ${isolated})
target_include_directories(m0boy_player PUBLIC include PRIVATE ${M0_PC})
target_link_libraries(m0boy_player PUBLIC SDL2::SDL2)
