add_library(m0_gba_bus STATIC gba_bus.c gba_ppu.c gba_audio.c gba_save.c gba_bios.c gba_run.c gba_code.c)
target_compile_features(m0_gba_bus PUBLIC c_std_99)
target_include_directories(m0_gba_bus PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
add_executable(m0_gba_boot gba_boot.c)
target_link_libraries(m0_gba_boot PRIVATE m0_gba_bus)
if(BUILD_TESTS)
    foreach(part devices bus lcd sequence parts fixed)
        add_executable(test_gba_${part} test_gba_${part}.c)
        target_link_libraries(test_gba_${part} PRIVATE m0_gba_bus)
        add_test(NAME gba_${part} COMMAND test_gba_${part})
    endforeach()
    add_executable(test_gba_port test_gba_port.c gba_bus.c gba_ppu.c gba_audio.c
        gba_save.c gba_bios.c gba_run.c gba_code.c)
    target_include_directories(test_gba_port PRIVATE $<TARGET_PROPERTY:m0_gba_bus,INCLUDE_DIRECTORIES>)
    target_compile_definitions(test_gba_port PRIVATE M0_ARM_PORT)
    add_test(NAME gba_port COMMAND test_gba_port)
    add_executable(test_gba_capture test_gba_capture.c gba_bus.c gba_ppu.c gba_audio.c
        gba_save.c gba_bios.c gba_run.c gba_code.c ../video/gba_capture.c
        ../../common/video/m0_vcapture.c)
    target_include_directories(test_gba_capture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../video ${CMAKE_CURRENT_SOURCE_DIR}/../../common/video
        ${CMAKE_CURRENT_SOURCE_DIR}/../../common/runtime)
    target_compile_definitions(test_gba_capture PRIVATE GBA_VIDEO_CAPTURE=1)
    add_test(NAME gba_capture COMMAND test_gba_capture)
endif()

if(BUILD_TESTS AND TARGET m0boy_vk)
    set(raw_shader "${CMAKE_CURRENT_BINARY_DIR}/gba_raw.h")
    set(ppu_shader "${CMAKE_CURRENT_SOURCE_DIR}/../video/gba_ppu.comp")
    add_custom_command(OUTPUT "${raw_shader}"
        COMMAND "${M0_GLSLANG}" -V -DGBA_RAW_BGR555=1 --vn gba_raw
            -o "${raw_shader}" "${ppu_shader}"
        DEPENDS "${ppu_shader}" VERBATIM)
    add_executable(test_gba_mode3 test_gba_mode3.c "${raw_shader}" gba_bus.c gba_ppu.c
        gba_audio.c gba_save.c gba_bios.c gba_run.c gba_code.c ../video/gba_capture.c)
    target_include_directories(test_gba_mode3 PRIVATE ${CMAKE_CURRENT_BINARY_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR} ../video ../../common/runtime)
    target_compile_definitions(test_gba_mode3 PRIVATE GBA_VIDEO_CAPTURE=1 GBA_TEST_OBJECTS=1)
    target_link_libraries(test_gba_mode3 PRIVATE m0boy_vk)
    add_test(NAME gba_read_resize COMMAND test_gba_mode3 resize)
    set_tests_properties(gba_read_resize PROPERTIES SKIP_RETURN_CODE 77
        ENVIRONMENT "M0_VK_READ_REUSE=1;M0_VK_READ_CACHED=1")
    add_test(NAME gba_video COMMAND test_gba_mode3)
    set_tests_properties(gba_video PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME gba_ring COMMAND test_gba_mode3 ring)
    set_tests_properties(gba_ring PROPERTIES SKIP_RETURN_CODE 77)
endif()

if(BUILD_TESTS AND TARGET m0boy_vk)
    set(hd_shader "${CMAKE_CURRENT_BINARY_DIR}/gba_hd.h")
    add_custom_command(OUTPUT "${hd_shader}"
        COMMAND "${M0_GLSLANG}" -V -DGBA_RAW_BGR555=1 -DGBA_MODE3_2X=1
            --vn gba_hd -o "${hd_shader}" "${ppu_shader}"
        DEPENDS "${ppu_shader}" VERBATIM)
    target_sources(test_gba_mode3 PRIVATE "${hd_shader}")
    add_test(NAME gba_mode3_2x COMMAND test_gba_mode3 2x)
    set_tests_properties(gba_mode3_2x PROPERTIES SKIP_RETURN_CODE 77)
endif()
