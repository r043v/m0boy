add_library(m0_gba_bus STATIC gba_bus.c gba_ppu.c gba_audio.c gba_save.c gba_bios.c gba_run.c gba_code.c)
target_compile_features(m0_gba_bus PUBLIC c_std_99)
target_include_directories(m0_gba_bus PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
add_executable(m0_gba_boot gba_boot.c)
target_link_libraries(m0_gba_boot PRIVATE m0_gba_bus)
if(BUILD_TESTS)
    foreach(part devices bus lcd sequence parts)
        add_executable(test_gba_${part} test_gba_${part}.c)
        target_link_libraries(test_gba_${part} PRIVATE m0_gba_bus)
        add_test(NAME gba_${part} COMMAND test_gba_${part})
    endforeach()
    add_executable(test_gba_capture test_gba_capture.c gba_bus.c gba_ppu.c gba_audio.c
        gba_save.c gba_bios.c gba_run.c gba_code.c ../video/gba_capture.c
        ../../common/video/m0_vcapture.c)
    target_include_directories(test_gba_capture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../video ${CMAKE_CURRENT_SOURCE_DIR}/../../common/video
        ${CMAKE_CURRENT_SOURCE_DIR}/../../common/runtime)
    target_compile_definitions(test_gba_capture PRIVATE GBA_VIDEO_CAPTURE=1)
    add_test(NAME gba_capture COMMAND test_gba_capture)
endif()
