# The Game Boy runtime as a set of linked-in machines: one build per cartridge
# shape, each cloned into INSTANCES copies whose symbols carry the prefix
# v<shape>m<instance>_ so they run side by side.
#
# m0boy_gb_variants(<target>
#     OUT <dir>              build directory; the archive is <dir>/libgblmach.a
#     VARIANTS <MBC:ERAM>... cartridge shapes
#     INSTANCES <n>          copies of each shape
#     [CGB 0|1]              Game Boy Color support
#     [FLAGS <string>]       compiler flags of the host build (LTO, PGO)
#     [DEFINES <d>...]       observation switches of the runtime
#     [CPU_DEFINES <d>...]   defines for the interpreter only (access hooks)
#     [HOOK_PREFIX <p>]      prefix of the host's hook names, cloned with the rest
#     [PATCH <file>])        the host's own change, applied to a copy
set(M0BOY_GB_CMAKE_DIR ${CMAKE_CURRENT_LIST_DIR})
include(${CMAKE_CURRENT_LIST_DIR}/gb_config.cmake)

# every cartridge shape gbl_cart_shape() (targets/meta/runtime/gbl_cart.h) can ask for
set(M0BOY_GB_SHAPES
  0:0
  1:0 1:0x800 1:0x2000 1:0x8000
  2:0x200
  3:0 3:0x800 3:0x2000 3:0x8000 3:0x10000 3:0x20000
  5:0 5:0x800 5:0x2000 5:0x8000 5:0x10000 5:0x20000
  6:0 6:0x800 6:0x2000 6:0x8000) # 6: HuC1

function(m0boy_gb_variants target)
  cmake_parse_arguments(A "" "OUT;INSTANCES;CGB;FLAGS;HOOK_PREFIX;PATCH"
    "VARIANTS;DEFINES;CPU_DEFINES" ${ARGN})
  get_filename_component(src ${M0BOY_GB_CMAKE_DIR}/../targets/meta/runtime ABSOLUTE)
  set(arch ${A_OUT}/libgblmach.a)
  # lists travel comma-separated: semicolons do not survive the build tool's shell
  list(JOIN A_VARIANTS "," variants)
  list(JOIN A_DEFINES "," defines)
  list(JOIN A_CPU_DEFINES "," cpu_defines)
  list(LENGTH A_VARIANTS count)
  file(GLOB common CONFIGURE_DEPENDS ${src}/../../common/runtime/*.h)
  set(script ${M0BOY_GB_CMAKE_DIR}/gb_variants_build.cmake)
  add_custom_command(OUTPUT ${arch}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${A_OUT}
    COMMAND ${CMAKE_COMMAND}
      -DM0GB_SRC=${src}
      -DM0GB_OUT=${A_OUT}
      -DM0GB_LIB=${arch}
      -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
      "-DBASE_FLAGS=${A_FLAGS}"
      -DM0GB_VARIANTS=${variants}
      -DM0GB_CGB=${A_CGB}
      -DM0GB_INSTANCES=${A_INSTANCES}
      -DM0GB_DEFINES=${defines}
      -DM0GB_CPU_DEFINES=${cpu_defines}
      -DM0GB_HOOK_PREFIX=${A_HOOK_PREFIX}
      -DM0GB_PATCH=${A_PATCH}
      -P ${script}
    DEPENDS ${M0BOY_GB_CMAKE_DIR}/gb_config.cmake
            ${src}/gbl_core.c ${src}/gbl_cpu.c ${src}/gbl_ppu.c ${src}/gbl_apu.c ${src}/gbl_boot_hle.c ${src}/gbl_boot_hle.h ${src}/gbl_bizstate.c
            ${src}/gbl.h ${src}/gbl_internal.h ${src}/gbl_options.h
            ${common} ${script} ${A_PATCH}
    COMMENT "Building the m0boy GB machine (${count} variants x ${A_INSTANCES} instances)"
    VERBATIM)
  add_custom_target(${target}_build DEPENDS ${arch})
  add_library(${target} STATIC IMPORTED GLOBAL)
  set_target_properties(${target} PROPERTIES IMPORTED_LOCATION ${arch})
  add_dependencies(${target} ${target}_build)
endfunction()
