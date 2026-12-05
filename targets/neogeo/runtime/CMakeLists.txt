set(ng_md "${CMAKE_CURRENT_SOURCE_DIR}/../../megadrive/runtime")
add_library(m0boy_neogeo_runtime STATIC neogeo.c neogeo_m68k.c)
target_include_directories(m0boy_neogeo_runtime PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}" "${ng_md}" "${CMAKE_CURRENT_SOURCE_DIR}/../../sg1000/runtime")
