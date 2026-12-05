set(ng_md "${CMAKE_CURRENT_SOURCE_DIR}/../../megadrive/runtime")
add_library(m0boy_neogeo_runtime STATIC neogeo.c neogeo_audio.c neogeo_m68k.c "${ng_md}/md_ym2612.c")
target_include_directories(m0boy_neogeo_runtime PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}" "${ng_md}" "${CMAKE_CURRENT_SOURCE_DIR}/../../sg1000/runtime")

find_package(LibArchive REQUIRED)
find_package(ZLIB REQUIRED)
add_library(m0boy_neogeo_rom STATIC neogeo_rom.c)
target_link_libraries(m0boy_neogeo_rom PUBLIC m0boy_neogeo_runtime PRIVATE LibArchive::LibArchive ZLIB::ZLIB)
