add_library(m0boy_saturn_runtime STATIC saturn_bus.c sh2.c saturn_image.c saturn_devices.c saturn_cd.c saturn_vdp.c)
target_include_directories(m0boy_saturn_runtime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
