set(ng_md "${CMAKE_CURRENT_SOURCE_DIR}/../../megadrive/runtime")
add_library(m0boy_neogeo_runtime STATIC neogeo.c neogeo_audio.c neogeo_bios_hle.c neogeo_m68k.c "${ng_md}/md_ym2612.c")
target_include_directories(m0boy_neogeo_runtime PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../../m68k/runtime" "${ng_md}" "${CMAKE_CURRENT_SOURCE_DIR}/../../sg1000/runtime"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../common/runtime")

set(M0BOY_NEOGEO_NATIVE_DIR "" CACHE PATH "The native/ directory of a project m0recomp generated")
if(M0BOY_NEOGEO_NATIVE_DIR)
  include("${M0BOY_NEOGEO_NATIVE_DIR}/sources.cmake")
  target_sources(m0boy_neogeo_runtime PRIVATE ${NEOGEO_NATIVE_SOURCES})
  target_compile_definitions(m0boy_neogeo_runtime PRIVATE NG_NATIVE=1)
endif()

find_package(LibArchive REQUIRED)
find_package(ZLIB REQUIRED)
add_library(m0boy_neogeo_rom STATIC neogeo_rom.c)
target_link_libraries(m0boy_neogeo_rom PUBLIC m0boy_neogeo_runtime PRIVATE LibArchive::LibArchive ZLIB::ZLIB)
