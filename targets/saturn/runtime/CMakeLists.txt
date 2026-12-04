add_library(m0boy_saturn_runtime STATIC saturn_bus.c sh2.c saturn_image.c saturn_devices.c saturn_cd.c saturn_vdp.c saturn_m68k.c ../../megadrive/runtime/md_full_cpu.c)
target_include_directories(m0boy_saturn_runtime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

# the sound 68000 is the Mega Drive core on an external bus; its global names are renamed so it cannot clash with another copy
set(SAT_MD_NAMES md_full_execute md_full_ext_reset md_full_ext_run md_full_frame md_full_hash md_full_idle md_full_step_interp
    md_full_read8 md_full_read16 md_full_write8 md_full_write16 md_full_gens_dma_line md_full_gens_dmaph md_full_gens_trip
    md_full_render_line md_full_sound_frame md_full_sound_line md_full_step_native md_rom md_rom_size)
set(SAT_MD_DEFS MD_EXT_BUS)
foreach(n ${SAT_MD_NAMES})
  list(APPEND SAT_MD_DEFS "${n}=sat68k_${n}")
endforeach()
set_source_files_properties(saturn_m68k.c ../../megadrive/runtime/md_full_cpu.c PROPERTIES COMPILE_DEFINITIONS "${SAT_MD_DEFS}")
target_include_directories(m0boy_saturn_runtime PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../megadrive/runtime" "${CMAKE_CURRENT_SOURCE_DIR}/../../sg1000/runtime")
