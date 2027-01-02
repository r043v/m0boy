# m0boy: m0recomp (the recompiler), the runtimes of every system and their
# PC hosts.  `cmake -G Ninja -B build . && ninja -C build` gives
# build/bin/m0recomp, which compile.sh uses.
cmake_minimum_required(VERSION 3.20...3.31) # oldest supported ... newest policies
include("${CMAKE_CURRENT_SOURCE_DIR}/targets/meta/host/prefer_compiler.cmake")
m0boy_select_host_compiler(C CXX)
# The version (targets/meta/VERSION) is stamped into every firmware
# ("m0recomp-meta x.y.z"); compile.sh offers to rebuild firmwares made by
# another version.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/targets/meta/VERSION" M0RECOMP_META_VERSION_FILE LIMIT_COUNT 1)
project(m0boy VERSION ${M0RECOMP_META_VERSION_FILE} LANGUAGES C CXX)
# Language levels: C runtimes, C++ tools
set(CMAKE_C_STANDARD 11) # runtimes
set(CMAKE_CXX_STANDARD 20) # tools and host players
set(CMAKE_CXX_STANDARD_REQUIRED TRUE)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release) # optimised unless asked otherwise
endif() # default build type
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin") # m0recomp, m0boy, tests
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib") # static libraries
# Link-time optimisation of every host binary (m0recomp, the hosts/players,
# the runtimes, and the deepeel tree built in-tree by recompiler/) when the
# toolchain supports it, and optional PGO.  The firmware targets are not
# affected: their per-game projects are generated and built separately by
# compile.sh (arm-none-eabi-gcc / PlatformIO), outside this build.
# A project that embeds this tree (deepeel) takes the libraries only and keeps its
# own optimisation settings.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/optimise.cmake")
endif()

include_directories("${CMAKE_CURRENT_SOURCE_DIR}/targets/common/runtime") # m0_state_io.h, in every runtime
if(NOT TARGET m0boy_saturn_runtime)   # an embedding project may bring a patched copy
    add_subdirectory(targets/saturn/runtime)
endif()
add_subdirectory(targets/neogeo/runtime)
add_subdirectory(recompiler) # m0recomp: decoders, front ends, emitters
add_library(m0boy_z80_runtime STATIC targets/sg1000/runtime/z80.c)
target_include_directories(m0boy_z80_runtime PUBLIC targets/sg1000/runtime)
target_link_libraries(m0boy_neogeo_runtime PUBLIC m0boy_z80_runtime)
if(NOT CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    return()
endif()

# From here on: this repository's own hosts, players, tools and tests.
add_library(m0boy_dos_runtime STATIC
    targets/dos/runtime/dos_x86.c
    targets/dos/runtime/dos_services.c
    targets/dos/runtime/dos_memext.c
    targets/dos/runtime/dos_stk.c
    targets/dos/runtime/dos_assets.c
    targets/dos/runtime/dos_le.c)
if(NOT MSVC)
  target_link_libraries(m0boy_dos_runtime PUBLIC m)
endif()
target_include_directories(m0boy_dos_runtime PUBLIC targets/dos/runtime)
add_executable(dos_host targets/dos/host/dos_host.c)
target_link_libraries(dos_host PRIVATE m0boy_dos_runtime)

add_library(m0boy_ws_runtime STATIC targets/wonderswan/runtime/ws.c
    targets/wonderswan/runtime/ws_cpu.c targets/wonderswan/runtime/ws_video.c
    targets/wonderswan/runtime/ws_eeprom.c targets/wonderswan/runtime/ws_uart.c
    targets/wonderswan/runtime/ws_audio.c targets/wonderswan/runtime/ws_rtc.c
    targets/wonderswan/runtime/ws_flash.c)
target_include_directories(m0boy_ws_runtime PUBLIC targets/wonderswan/runtime)
target_compile_definitions(m0boy_ws_runtime PUBLIC WS_ENABLE_BIZHAWK_TIMING=1)
# The same runtime for a GPU compositor: its RAM writers mark what changed (targets/wonderswan/video).
add_library(m0boy_ws_runtime_video STATIC EXCLUDE_FROM_ALL targets/wonderswan/runtime/ws.c
    targets/wonderswan/runtime/ws_cpu.c targets/wonderswan/runtime/ws_video.c
    targets/wonderswan/runtime/ws_eeprom.c targets/wonderswan/runtime/ws_uart.c
    targets/wonderswan/runtime/ws_audio.c targets/wonderswan/runtime/ws_rtc.c
    targets/wonderswan/runtime/ws_flash.c targets/wonderswan/video/ws_capture.c
    targets/common/video/m0_vcapture.c)
target_include_directories(m0boy_ws_runtime_video PUBLIC targets/wonderswan/runtime targets/wonderswan/video
    targets/common/video)
target_compile_definitions(m0boy_ws_runtime_video PUBLIC WS_ENABLE_BIZHAWK_TIMING=1 WS_VIDEO_CAPTURE=1)
add_subdirectory(targets/common/video)
add_executable(ws_video_bench EXCLUDE_FROM_ALL targets/wonderswan/tests/ws_video_bench.c)
target_link_libraries(ws_video_bench PRIVATE m0boy_ws_runtime_video)
add_executable(ws_host targets/wonderswan/host/ws_host.c)
target_include_directories(ws_host PRIVATE targets/common/host targets/common/runtime)
target_link_libraries(ws_host PRIVATE m0boy_ws_runtime)
find_package(SDL2 QUIET)
if(SDL2_FOUND AND NOT MSVC)
    add_subdirectory(player)
    target_link_libraries(m0boy PRIVATE m0boy_player)
    target_compile_definitions(m0boy PRIVATE M0BOY_HAVE_PLAYER=1)
endif()
if(TARGET SDL2::SDL2)
    target_compile_definitions(dos_host PRIVATE DOS_HOST_SDL=1)
    target_link_libraries(dos_host PRIVATE SDL2::SDL2)
    target_sources(dos_host PRIVATE targets/dos/host/dos_window.c targets/consoles/pc/pc_frontend.c)
    target_include_directories(dos_host PRIVATE targets/consoles/pc)
    add_executable(test_dos_window_state tests/test_dos_window_state.c
                   targets/dos/host/dos_window.c targets/consoles/pc/pc_frontend.c)
    target_include_directories(test_dos_window_state PRIVATE targets/dos/host targets/consoles/pc)
    target_link_libraries(test_dos_window_state PRIVATE m0boy_dos_runtime SDL2::SDL2)
    add_executable(ws_play targets/wonderswan/host/ws_play.c targets/consoles/pc/pc_frontend.c)
    target_include_directories(ws_play PRIVATE targets/consoles/pc)
    target_link_libraries(ws_play PRIVATE m0boy_ws_runtime SDL2::SDL2)
endif()
# The Vectrex PC host's raster, at its size and three times larger (targets/vectrex/tests).
if(TARGET SDL2::SDL2 AND NOT MSVC)
    foreach(scale 1 3)
        add_executable(vectrex_video_bench_x${scale} EXCLUDE_FROM_ALL targets/vectrex/tests/vectrex_video_bench.c
            targets/vectrex/runtime/vectrex.c targets/vectrex/runtime/m6809.c targets/vectrex/runtime/m6809_run.c
            targets/vectrex/runtime/via.c targets/vectrex/runtime/psg.c targets/consoles/pc/pc_frontend.c)
        target_compile_definitions(vectrex_video_bench_x${scale} PRIVATE VX_SCALE=${scale} VX_COVERAGE=1) # the host does not build without it
        target_include_directories(vectrex_video_bench_x${scale} PRIVATE targets/vectrex/runtime
            targets/consoles/pc targets/common/host targets/common/video)
        target_link_libraries(vectrex_video_bench_x${scale} PRIVATE SDL2::SDL2 m)
    endforeach()
endif()
add_library(m0boy_m0plus_runtime STATIC targets/m0plus/runtime/m0_cpu.c
    targets/m0plus/runtime/m0_machine.c targets/m0plus/runtime/lpc11u68.c
    targets/m0plus/runtime/samd21.c targets/m0plus/runtime/m0_sdcard.c)
target_include_directories(m0boy_m0plus_runtime PUBLIC targets/m0plus/runtime)

add_library(m0boy_sg1000_runtime STATIC targets/sg1000/runtime/sg1000.c targets/sg1000/runtime/sg_audio.c targets/sg1000/runtime/tms9918.c)
target_include_directories(m0boy_sg1000_runtime PUBLIC targets/common/runtime) # sg_psg.h
target_link_libraries(m0boy_sg1000_runtime PUBLIC m0boy_z80_runtime)
add_executable(sg1000_host targets/sg1000/host/sg_host.c)
target_include_directories(sg1000_host PRIVATE targets/common/host) # m0_explore.h
target_link_libraries(sg1000_host PRIVATE m0boy_sg1000_runtime)
# The same runtime with the line capture of the GPU compositor (VRAM marks).
add_library(m0boy_sg1000_runtime_video STATIC EXCLUDE_FROM_ALL targets/sg1000/runtime/sg1000.c
    targets/sg1000/runtime/sg_audio.c targets/sg1000/runtime/tms9918.c
    targets/sg1000/video/sg_capture.c targets/common/video/m0_vcapture.c)
target_include_directories(m0boy_sg1000_runtime_video PUBLIC targets/sg1000/runtime targets/sg1000/video
    targets/common/video)
target_link_libraries(m0boy_sg1000_runtime_video PUBLIC m0boy_z80_runtime)
target_compile_definitions(m0boy_sg1000_runtime_video PUBLIC SG_VIDEO_CAPTURE=1 SG_OUT_WIDTH=256)
add_executable(sg_video_bench EXCLUDE_FROM_ALL targets/sg1000/tests/sg_video_bench.c)
target_link_libraries(sg_video_bench PRIVATE m0boy_sg1000_runtime_video)
# The NES runtime with the GPU compositor's line capture (nametable and
# CHR-RAM dirty marks, reference renderer kept as the oracle).
add_library(m0boy_nes_runtime_video STATIC EXCLUDE_FROM_ALL targets/nes/runtime/nes.c
    targets/nes/runtime/6502.c targets/nes/runtime/ppu.c targets/nes/runtime/apu.c
    targets/nes/video/nes_capture.c targets/common/video/m0_vcapture.c)
target_include_directories(m0boy_nes_runtime_video PUBLIC targets/nes/runtime targets/nes/video
    targets/common/video targets/common/runtime)
target_compile_definitions(m0boy_nes_runtime_video PUBLIC NES_VIDEO_CAPTURE=1 NES_PPU_REFERENCE=1)
add_executable(nes_video_bench EXCLUDE_FROM_ALL targets/nes/tests/nes_video_bench.c)
target_link_libraries(nes_video_bench PRIVATE m0boy_nes_runtime_video)
# The PC Engine runtime with the GPU compositor's line capture.
add_library(m0boy_pce_runtime_video STATIC EXCLUDE_FROM_ALL targets/pce/runtime/pce.c
    targets/pce/runtime/huc6280.c targets/pce/runtime/vdc.c targets/pce/runtime/psg.c
    targets/pce/video/pce_capture.c targets/common/video/m0_vcapture.c)
target_include_directories(m0boy_pce_runtime_video PUBLIC targets/pce/runtime targets/pce/video
    targets/common/video targets/common/runtime)
target_compile_definitions(m0boy_pce_runtime_video PUBLIC PCE_VIDEO_CAPTURE=1)
add_executable(pce_video_bench EXCLUDE_FROM_ALL targets/pce/tests/pce_video_bench.c)
target_link_libraries(pce_video_bench PRIVATE m0boy_pce_runtime_video)
# The Neo Geo Pocket runtime with the GPU compositor's line capture.
add_library(m0boy_ngp_runtime_video STATIC EXCLUDE_FROM_ALL targets/ngp/runtime/ngp.c
    targets/ngp/runtime/ngp_cpu.c targets/ngp/runtime/ngp_gfx.c targets/ngp/runtime/ngp_psg.c
    targets/ngp/runtime/ngp_z80.c targets/ngp/runtime/ngp_bios.c targets/sg1000/runtime/z80.c
    targets/ngp/video/ngp_capture.c targets/common/video/m0_vcapture.c)
target_include_directories(m0boy_ngp_runtime_video PUBLIC targets/ngp/runtime targets/ngp/video
    targets/sg1000/runtime targets/common/video targets/common/runtime)
target_compile_definitions(m0boy_ngp_runtime_video PUBLIC NGP_VIDEO_CAPTURE=1)
add_executable(ngp_video_bench EXCLUDE_FROM_ALL targets/ngp/tests/ngp_video_bench.c)
target_link_libraries(ngp_video_bench PRIVATE m0boy_ngp_runtime_video)
# The Mega Drive VDP line renderer with the GPU compositor's capture.
add_library(m0boy_md_video STATIC EXCLUDE_FROM_ALL targets/megadrive/runtime/md_full_video.c
    targets/megadrive/video/md_capture.c targets/common/video/m0_vcapture.c)
target_include_directories(m0boy_md_video PUBLIC targets/megadrive/runtime targets/megadrive/video
    targets/m68k/runtime targets/sg1000/runtime targets/common/video targets/common/runtime)
target_compile_definitions(m0boy_md_video PUBLIC MD_VIDEO_CAPTURE=1)
add_executable(md_video_bench EXCLUDE_FROM_ALL targets/megadrive/tests/md_video_bench.c)
target_link_libraries(md_video_bench PRIVATE m0boy_md_video)
# The SNES PPU line renderer with the GPU compositor's capture.
add_library(m0boy_snes_video STATIC EXCLUDE_FROM_ALL targets/snes/runtime/snes_ppu.c
    targets/snes/video/snes_capture.c targets/common/video/m0_vcapture.c targets/snes/tests/snes_video_stubs.c)
target_include_directories(m0boy_snes_video PUBLIC targets/snes/runtime targets/snes/video
    targets/common/video targets/common/runtime targets/snes/tests)
target_compile_definitions(m0boy_snes_video PUBLIC SNES_VIDEO_CAPTURE=1)
add_executable(snes_video_bench EXCLUDE_FROM_ALL targets/snes/tests/snes_video_bench.c)
target_link_libraries(snes_video_bench PRIVATE m0boy_snes_video)
# The GBA scanline renderer with the GPU compositor's capture.
add_library(m0boy_gba_video STATIC EXCLUDE_FROM_ALL targets/gba/runtime/gba_ppu.c
    targets/gba/video/gba_capture.c targets/common/video/m0_vcapture.c)
target_include_directories(m0boy_gba_video PUBLIC targets/gba/runtime targets/gba/video
    targets/common/video targets/common/runtime)
target_compile_definitions(m0boy_gba_video PUBLIC GBA_VIDEO_CAPTURE=1)
add_executable(gba_video_bench EXCLUDE_FROM_ALL targets/gba/tests/gba_video_bench.c)
target_link_libraries(gba_video_bench PRIVATE m0boy_gba_video)
# The Neo Geo runtime with the GPU compositor's line capture.
add_library(m0boy_neogeo_video STATIC EXCLUDE_FROM_ALL targets/neogeo/runtime/neogeo.c
    targets/neogeo/runtime/neogeo_audio.c targets/neogeo/runtime/neogeo_bios_hle.c
    targets/neogeo/runtime/neogeo_m68k.c targets/megadrive/runtime/md_ym2612.c
    targets/sg1000/runtime/z80.c targets/neogeo/video/neogeo_capture.c
    targets/common/video/m0_vcapture.c)
target_include_directories(m0boy_neogeo_video PUBLIC targets/neogeo/runtime targets/neogeo/video
    targets/m68k/runtime targets/megadrive/runtime targets/sg1000/runtime
    targets/common/video targets/common/runtime)
target_link_libraries(m0boy_neogeo_video PUBLIC m)
target_compile_definitions(m0boy_neogeo_video PUBLIC NG_VIDEO_CAPTURE=1)
add_executable(neogeo_video_bench EXCLUDE_FROM_ALL targets/neogeo/tests/neogeo_video_bench.c)
target_link_libraries(neogeo_video_bench PRIVATE m0boy_neogeo_video)
# MSX: the SG-1000 runtime with its memory map, ports and BIOS replaced (SG_MSX).
add_library(m0boy_msx_runtime STATIC targets/sg1000/runtime/sg1000.c targets/sg1000/runtime/tms9918.c
    targets/msx/runtime/msx.c targets/msx/runtime/msx_ay.c)
target_include_directories(m0boy_msx_runtime PUBLIC targets/common/runtime targets/sg1000/runtime)
target_link_libraries(m0boy_msx_runtime PUBLIC m0boy_z80_runtime)
target_compile_definitions(m0boy_msx_runtime PUBLIC SG_MSX=1 SG_MSX_RAM=16384 SG_MIX_SLOTS=48 SG_MSX_TRACE=1) # TRACE: the frames that read each ROM sector, for the storage plan
add_executable(msx_host targets/sg1000/host/sg_host.c)
target_include_directories(msx_host PRIVATE targets/common/host) # m0_explore.h
target_link_libraries(msx_host PRIVATE m0boy_msx_runtime)
add_library(m0boy_msx_runtime_video STATIC EXCLUDE_FROM_ALL targets/sg1000/runtime/sg1000.c
    targets/sg1000/runtime/tms9918.c targets/msx/runtime/msx.c targets/msx/runtime/msx_ay.c
    targets/sg1000/video/sg_capture.c targets/common/video/m0_vcapture.c)
target_include_directories(m0boy_msx_runtime_video PUBLIC targets/common/runtime targets/sg1000/runtime
    targets/sg1000/video targets/msx/runtime targets/common/video)
target_link_libraries(m0boy_msx_runtime_video PUBLIC m0boy_z80_runtime)
target_compile_definitions(m0boy_msx_runtime_video PUBLIC SG_MSX=1 SG_MSX_RAM=16384 SG_MIX_SLOTS=48
    SG_MSX_TRACE=1 SG_VIDEO_CAPTURE=1 SG_OUT_WIDTH=256)
add_executable(msx_video_bench EXCLUDE_FROM_ALL targets/sg1000/tests/msx_video_bench.c)
target_link_libraries(msx_video_bench PRIVATE m0boy_msx_runtime_video)
add_library(m0boy_gg_runtime STATIC targets/gamegear/runtime/gg.c targets/gamegear/runtime/gg_vdp.c targets/gamegear/runtime/gg_psg.c)
target_include_directories(m0boy_gg_runtime PUBLIC targets/gamegear/runtime)
target_include_directories(m0boy_gg_runtime PUBLIC targets/common/runtime) # sg_psg.h
target_link_libraries(m0boy_gg_runtime PUBLIC m0boy_z80_runtime)
target_compile_definitions(m0boy_gg_runtime PUBLIC GG_ROM_TRACE=1) # host profiling of ROM data reads
add_executable(gg_host targets/gamegear/host/gg_host.c)
target_include_directories(gg_host PRIVATE targets/common/host) # m0_explore.h
target_link_libraries(gg_host PRIVATE m0boy_gg_runtime)
# The same Game Gear / Master System runtimes with the line capture of the GPU
# compositor.  The SMS variant is built with its 256-pixel panel like a
# generated Master System project.
add_library(m0boy_gg_runtime_video STATIC EXCLUDE_FROM_ALL targets/gamegear/runtime/gg.c
    targets/gamegear/runtime/gg_vdp.c targets/gamegear/runtime/gg_psg.c
    targets/gamegear/video/gg_capture.c targets/common/video/m0_vcapture.c)
target_include_directories(m0boy_gg_runtime_video PUBLIC targets/gamegear/runtime targets/gamegear/video
    targets/common/video)
target_link_libraries(m0boy_gg_runtime_video PUBLIC m0boy_z80_runtime)
target_compile_definitions(m0boy_gg_runtime_video PUBLIC GG_VIDEO_CAPTURE=1 GG_SMS=0)
add_library(m0boy_sms_runtime_video STATIC EXCLUDE_FROM_ALL targets/gamegear/runtime/gg.c
    targets/gamegear/runtime/gg_vdp.c targets/gamegear/runtime/gg_psg.c
    targets/gamegear/video/gg_capture.c targets/common/video/m0_vcapture.c)
target_include_directories(m0boy_sms_runtime_video PUBLIC targets/gamegear/runtime targets/gamegear/video
    targets/common/video)
target_link_libraries(m0boy_sms_runtime_video PUBLIC m0boy_z80_runtime)
target_compile_definitions(m0boy_sms_runtime_video PUBLIC GG_VIDEO_CAPTURE=1 GG_SMS=1 GG_OUT_WIDTH=256)
add_executable(gg_video_bench EXCLUDE_FROM_ALL targets/gamegear/tests/gg_video_bench.c)
target_link_libraries(gg_video_bench PRIVATE m0boy_gg_runtime_video)
add_executable(sms_video_bench EXCLUDE_FROM_ALL targets/gamegear/tests/gg_video_bench.c)
target_link_libraries(sms_video_bench PRIVATE m0boy_sms_runtime_video)
# Neo Geo Pocket desktop harness.
add_executable(ngp_host targets/ngp/host/ngp_host.c targets/ngp/runtime/ngp.c
    targets/ngp/runtime/ngp_cpu.c targets/ngp/runtime/ngp_gfx.c targets/ngp/runtime/ngp_psg.c
    targets/ngp/runtime/ngp_z80.c targets/ngp/runtime/ngp_bios.c
    targets/sg1000/runtime/z80.c)
target_include_directories(ngp_host PRIVATE targets/ngp/runtime targets/sg1000/runtime targets/common/host)

add_executable(snes_host targets/snes/host/snes_host.c targets/snes/runtime/snes.c
    targets/snes/runtime/snes_cpu.c targets/snes/runtime/snes_ppu.c targets/snes/runtime/snes_smp.c targets/snes/runtime/snes_dsp.c targets/snes/runtime/snes_dsp1.c targets/snes/runtime/snes_fx.c targets/snes/runtime/snes_sa1.c targets/snes/runtime/snes_sdd1.c
    targets/snes/runtime/snes_spc7110.c targets/snes/runtime/snes_obc1.c targets/snes/runtime/snes_rtc.c targets/snes/runtime/snes_upd.c targets/snes/runtime/snes_cx4.c)
target_compile_definitions(snes_host PRIVATE SNES_TRACE=1)
target_include_directories(snes_host PRIVATE targets/consoles/pc targets/common/host targets/common/runtime)
target_link_libraries(snes_host PRIVATE m)
# Card cache and flash residency simulated on host ROM traces (tools/profile).
add_executable(m0romsim tools/profile/m0romsim.cpp)
target_link_libraries(m0romsim PRIVATE m0boy_rom_storage)
# Desktop play is optional; firmware and the reference harness remain headless.
if(TARGET SDL2::SDL2)
    add_executable(sg1000_play targets/sg1000/host/sg_player.c targets/consoles/pc/pc_frontend.c)
    target_include_directories(sg1000_play PRIVATE targets/consoles/pc)
    if(TARGET SDL2::SDL2main)
        target_link_libraries(sg1000_play PRIVATE SDL2::SDL2main)
    endif()
    target_link_libraries(sg1000_play PRIVATE m0boy_sg1000_runtime SDL2::SDL2)
endif()


option(BUILD_TESTS "Build the tests" OFF)
if(BUILD_TESTS) # ctest entries below
    enable_testing() # registers the add_test() calls
    add_executable(test_patterns tests/test_patterns.cpp recompiler/src/patterns/loop.cpp)
    target_include_directories(test_patterns PRIVATE recompiler/include)
    target_compile_features(test_patterns PRIVATE cxx_std_17)
    add_test(NAME patterns COMMAND test_patterns)
    add_executable(dos_x86_test targets/dos/tests/dos_x86_test.c)
    target_link_libraries(dos_x86_test PRIVATE m0boy_dos_runtime)
    add_test(NAME dos_x86_test COMMAND dos_x86_test)
    if(TARGET test_dos_window_state)
        add_test(NAME dos_window_state COMMAND test_dos_window_state)
        set_tests_properties(dos_window_state PROPERTIES ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    endif()
    add_executable(nes_fidelity_test targets/nes/tests/nes_fidelity_test.c targets/nes/runtime/nes.c
        targets/nes/runtime/6502.c targets/nes/runtime/ppu.c targets/nes/runtime/apu.c)
    target_include_directories(nes_fidelity_test PRIVATE targets/nes/runtime targets/common/runtime)
    target_compile_definitions(nes_fidelity_test PRIVATE NES_PPU_REFERENCE=1 NES_TRACE=1)
    add_test(NAME nes_fidelity COMMAND nes_fidelity_test)
    add_executable(test_nes_port_io tests/test_nes_port_io.c targets/nes/runtime/nes.c
        targets/nes/runtime/6502.c targets/nes/runtime/ppu.c targets/nes/runtime/apu.c)
    target_include_directories(test_nes_port_io PRIVATE targets/nes/runtime targets/common/runtime)
    target_compile_definitions(test_nes_port_io PRIVATE NES_PORT=1 M0_NO_INPUT_PROBE=1 "M0_TL=")
    add_test(NAME nes_port_io COMMAND test_nes_port_io)
    if(NOT Python3_EXECUTABLE)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
    endif()
    add_test(NAME dos_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_dos_e2e.py"
                "$<TARGET_FILE:m0recomp>" "$<TARGET_FILE:dos_host>")
    set_tests_properties(dos_end_to_end PROPERTIES TIMEOUT 300)
    add_test(NAME dos_real
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_dos_real.py" "$<TARGET_FILE:m0recomp>")
    set_tests_properties(dos_real PROPERTIES TIMEOUT 600)
    add_test(NAME dos_real_random
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_dos_real_random.py" "$<TARGET_FILE:m0recomp>")
    set_tests_properties(dos_real_random PROPERTIES TIMEOUT 900)
    add_executable(test_x86_decoder tests/test_x86_decoder.cpp)
    target_link_libraries(test_x86_decoder PRIVATE m0boy_cpu_x86)
    add_test(NAME x86_decoder COMMAND test_x86_decoder)
endif()
add_subdirectory(targets/gp32/runtime)
add_subdirectory(targets/gba/runtime)
add_executable(neogeo_host targets/neogeo/host/neogeo_host.c)
target_link_libraries(neogeo_host PRIVATE m0boy_neogeo_rom)
add_dependencies(m0boy neogeo_host)
if(TARGET SDL2::SDL2)
    target_sources(neogeo_host PRIVATE targets/consoles/pc/pc_frontend.c)
    target_include_directories(neogeo_host PRIVATE targets/consoles/pc)
    target_compile_definitions(neogeo_host PRIVATE NEOGEO_HOST_SDL=1)
    if(TARGET SDL2::SDL2main)
        target_link_libraries(neogeo_host PRIVATE SDL2::SDL2main)
    endif()
    target_link_libraries(neogeo_host PRIVATE SDL2::SDL2)
endif()

add_executable(saturn_host targets/saturn/host/saturn_host.c)
target_link_libraries(saturn_host PRIVATE m0boy_saturn_runtime)
if(TARGET SDL2::SDL2)
    target_sources(saturn_host PRIVATE targets/saturn/host/saturn_window.c targets/consoles/pc/pc_frontend.c)
    target_compile_definitions(saturn_host PRIVATE SATURN_HOST_SDL=1)
    target_link_libraries(saturn_host PRIVATE SDL2::SDL2)
    add_subdirectory(targets/saturn/video)
    if(TARGET m0boy_saturn_vulkan)
        target_compile_definitions(saturn_host PRIVATE SATURN_HOST_VULKAN=1)
        target_link_libraries(saturn_host PRIVATE m0boy_saturn_vulkan)
    endif()
endif()
if(BUILD_TESTS)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_executable(saturn_block_test tests/saturn_block_test.c)
    target_link_libraries(saturn_block_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_blocks COMMAND saturn_block_test)
    if(NOT CMAKE_CROSSCOMPILING)
        add_executable(saturn_emit_blocks tests/saturn_emit_blocks.cpp)
        add_custom_command(OUTPUT traces/saturn_blocks.inc
            COMMAND ${CMAKE_COMMAND} -E make_directory traces
            COMMAND saturn_emit_blocks traces/saturn_blocks.inc
            DEPENDS saturn_emit_blocks)
        add_executable(saturn_trace_test tests/saturn_trace_test.c targets/saturn/runtime/sh2.c
            traces/saturn_blocks.inc)
        target_compile_definitions(saturn_trace_test PRIVATE SATURN_TRACE_PROFILE SATURN_WAIT_CACHE SATURN_WAIT_CACHE_TEST)
        target_include_directories(saturn_trace_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/traces")
        target_link_libraries(saturn_trace_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_traces COMMAND saturn_trace_test)
    endif()
    if(NOT CMAKE_CROSSCOMPILING)
        # the slave's FTCSR park against instruction by instruction stepping: sh2.c is compiled again
        # with the stepping hook of the test (SATURN_PARK_TEST)
        add_executable(saturn_park_test tests/saturn_park_test.c targets/saturn/runtime/sh2.c)
        target_compile_definitions(saturn_park_test PRIVATE SATURN_PARK_TEST)
        target_link_libraries(saturn_park_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_park COMMAND saturn_park_test)
        add_executable(saturn_dma_end_test tests/saturn_dma_end_test.c)
        target_link_libraries(saturn_dma_end_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_dma_end COMMAND saturn_dma_end_test)
    endif()
    if(NOT CMAKE_CROSSCOMPILING)
        # the recompiled runs against the interpreter: a synthetic program and its profile written at
        # build time, the emitter of m0recomp, and sh2.c compiled again with the generated code
        add_executable(saturn_emit_code tests/saturn_emit_code.cpp)
        target_include_directories(saturn_emit_code PRIVATE recompiler/include)
        target_link_libraries(saturn_emit_code PRIVATE m0boy_saturn_runtime)
        add_custom_command(OUTPUT code/saturn_code_fixture.h code/rows.txt
            COMMAND ${CMAKE_COMMAND} -E make_directory code
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_code_fixture.py
                code/saturn_code_fixture.h code/rows.txt
                DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_code_fixture.py)
        add_custom_command(OUTPUT code/saturn_code.inc
            COMMAND saturn_emit_code code/rows.txt code/saturn_code.inc
            DEPENDS saturn_emit_code code/rows.txt
            COMMENT "Emitting the recompiled runs of the code test" VERBATIM)
        # sh2.c twice: the translation unit with the tables, and a generated copy of it with SATURN_CODE_PART 0
        # (every part): the runs are external functions and the interpreter is duplicated, as in a
        # profile too large for one unit
        file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/code/sh2_part.c" INPUT "${CMAKE_CURRENT_SOURCE_DIR}/targets/saturn/runtime/sh2.c")
        set_source_files_properties(code/sh2_part.c PROPERTIES COMPILE_DEFINITIONS "SATURN_CODE_PART=0")
        add_executable(saturn_code_test tests/saturn_code_test.c targets/saturn/runtime/sh2.c code/sh2_part.c
            code/saturn_code_fixture.h code/saturn_code.inc)
        target_include_directories(saturn_code_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/code" "${CMAKE_CURRENT_SOURCE_DIR}/targets/saturn/runtime")
        target_compile_definitions(saturn_code_test PRIVATE SATURN_CODE_HEADER="saturn_code.inc")
        target_link_options(saturn_code_test PRIVATE "-Wl,--allow-multiple-definition")
        target_link_libraries(saturn_code_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_code COMMAND saturn_code_test)
        add_executable(saturn_cov_torn_test tests/saturn_cov_torn_test.cpp)
        target_include_directories(saturn_cov_torn_test PRIVATE recompiler/src recompiler/include targets/saturn/runtime)
        add_test(NAME saturn_cov_torn COMMAND saturn_cov_torn_test)
        # the port build (SATURN_PORT): every sequential opcode, its generated C against the port's interpreter
        add_executable(saturn_emit_port tests/saturn_emit_port.cpp recompiler/src/patterns/loop.cpp recompiler/src/cpu/m68k/emitter.cpp)
        target_include_directories(saturn_emit_port PRIVATE recompiler/src recompiler/include targets/megadrive/runtime)
        target_link_libraries(saturn_emit_port PRIVATE m0boy_saturn_runtime)
        add_custom_command(OUTPUT port/port_table.c port/port_code_1.c
            DEPENDS saturn_emit_port tests/saturn_port_rows.py
            COMMAND ${CMAKE_COMMAND} -E make_directory port
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_port_rows.py > port/rows.txt
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_port_rows.py edits > port/edits.txt
            COMMAND saturn_emit_port port port/rows.txt port/edits.txt)
        get_target_property(saturn_port_runtime m0boy_saturn_runtime SOURCES)
        list(FILTER saturn_port_runtime INCLUDE REGEX "^(saturn_|sh2)[a-z0-9_]*\\.c$")
        list(REMOVE_ITEM saturn_port_runtime saturn_m68k.c)   # the sound CPU: this one would want compiled programs
        list(TRANSFORM saturn_port_runtime PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/targets/saturn/runtime/")
        add_executable(saturn_port_test tests/saturn_port_test.c port/port_table.c port/port_code_1.c ${saturn_port_runtime})
        target_compile_definitions(saturn_port_test PRIVATE SATURN_PORT=1 SATURN_PORT_TEST=1)
        target_link_options(saturn_port_test PRIVATE "-Wl,--allow-multiple-definition")
        target_link_libraries(saturn_port_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_port COMMAND saturn_port_test)
        add_test(NAME saturn_port_cuts COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_port_cuts.py $<TARGET_FILE:saturn_emit_port>)
        # R2: wait-loop categories, ambiguous inventory, pilot exits and an intact compute loop
        add_custom_command(OUTPUT wait/rows.txt
            COMMAND ${CMAKE_COMMAND} -E make_directory wait
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_wait_rows.py wait/rows.txt
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_wait_rows.py)
        add_custom_command(OUTPUT wait/port_table.c wait/port_code_1.c wait/port_waits.txt
            COMMAND saturn_emit_port wait wait/rows.txt
            DEPENDS saturn_emit_port wait/rows.txt)
        add_executable(saturn_wait_test tests/saturn_wait_test.c wait/port_table.c wait/port_code_1.c ${saturn_port_runtime})
        target_compile_definitions(saturn_wait_test PRIVATE SATURN_PORT=1 SATURN_PORT_TEST=1)
        target_link_options(saturn_wait_test PRIVATE "-Wl,--allow-multiple-definition")
        target_link_libraries(saturn_wait_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_wait COMMAND saturn_wait_test
            ${CMAKE_CURRENT_BINARY_DIR}/wait/port_waits.txt ${CMAKE_CURRENT_BINARY_DIR}/wait/port_code_1.c)
        # R3: no cycle counting under SATURN_NATIVE_SYNC, line-effect IRQ order and countdown loops
        add_custom_command(OUTPUT sync/rows.txt
            COMMAND ${CMAKE_COMMAND} -E make_directory sync
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_sync_rows.py sync/rows.txt
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_sync_rows.py)
        add_custom_command(OUTPUT sync/port_table.c sync/port_code_1.c sync/port_waits.txt
            COMMAND saturn_emit_port sync sync/rows.txt
            DEPENDS saturn_emit_port sync/rows.txt)
        add_executable(saturn_sync_test tests/saturn_sync_test.c sync/port_table.c sync/port_code_1.c ${saturn_port_runtime})
        target_compile_definitions(saturn_sync_test PRIVATE SATURN_PORT=1 SATURN_PORT_TEST=1 SATURN_NATIVE_SYNC=1)
        target_link_options(saturn_sync_test PRIVATE "-Wl,--allow-multiple-definition")
        target_link_libraries(saturn_sync_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_sync COMMAND saturn_sync_test
            ${CMAKE_CURRENT_BINARY_DIR}/sync/port_code_1.c ${CMAKE_CURRENT_BINARY_DIR}/sync/port_waits.txt)
        # R4: known device accesses as direct calls, direct DMA copy and programmed end IRQ
        add_custom_command(OUTPUT dev/rows.txt dev/pilot.bin
            COMMAND ${CMAKE_COMMAND} -E make_directory dev
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_dev_rows.py dev/rows.txt dev/pilot.bin
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_dev_rows.py)
        add_custom_command(OUTPUT dev/port_table.c dev/port_code_1.c dev/port_waits.txt
            COMMAND saturn_emit_port dev dev/rows.txt
            DEPENDS saturn_emit_port dev/rows.txt)
        add_executable(saturn_dev_test tests/saturn_dev_test.c dev/port_table.c dev/port_code_1.c ${saturn_port_runtime})
        target_compile_definitions(saturn_dev_test PRIVATE SATURN_PORT=1 SATURN_PORT_TEST=1 SATURN_NATIVE_SYNC=1)
        target_link_options(saturn_dev_test PRIVATE "-Wl,--allow-multiple-definition")
        target_link_libraries(saturn_dev_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_dev COMMAND saturn_dev_test
            ${CMAKE_CURRENT_BINARY_DIR}/dev/port_code_1.c ${CMAKE_CURRENT_BINARY_DIR}/dev/port_waits.txt
            ${CMAKE_CURRENT_BINARY_DIR}/dev/pilot.bin)
        # R5: nested direct C call chain, local registers and return after HBlank IRQ
        add_custom_command(OUTPUT fn/rows.txt fn/pilot.bin
            COMMAND ${CMAKE_COMMAND} -E make_directory fn
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_fn_rows.py fn/rows.txt fn/pilot.bin
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_fn_rows.py)
        add_custom_command(OUTPUT fn/port_table.c fn/port_code_1.c fn/port_waits.txt
            COMMAND saturn_emit_port fn fn/rows.txt
            DEPENDS saturn_emit_port fn/rows.txt)
        add_executable(saturn_fn_test tests/saturn_fn_test.c fn/port_table.c fn/port_code_1.c ${saturn_port_runtime})
        target_compile_definitions(saturn_fn_test PRIVATE SATURN_PORT=1 SATURN_PORT_TEST=1 SATURN_NATIVE_SYNC=1)
        target_link_options(saturn_fn_test PRIVATE "-Wl,--allow-multiple-definition")
        target_link_libraries(saturn_fn_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_fn COMMAND saturn_fn_test
            ${CMAKE_CURRENT_BINARY_DIR}/fn/port_code_1.c ${CMAKE_CURRENT_BINARY_DIR}/fn/port_waits.txt
            ${CMAKE_CURRENT_BINARY_DIR}/fn/pilot.bin)
        # R6: slave SH-2 on its thread, publication order, sound 68000 task and samples under host load
        add_custom_command(OUTPUT r6/rows.txt r6/pilot.bin
            COMMAND ${CMAKE_COMMAND} -E make_directory r6
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_r6_rows.py r6/rows.txt r6/pilot.bin
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_r6_rows.py)
        add_custom_command(OUTPUT r6/port_table.c r6/port_code_1.c r6/port_waits.txt r6/port_sound.c r6/port_dsp.c
            COMMAND saturn_emit_port r6 r6/rows.txt
            DEPENDS saturn_emit_port r6/rows.txt)
        set(saturn_r6_runtime ${saturn_port_runtime})
        list(APPEND saturn_r6_runtime ${CMAKE_CURRENT_SOURCE_DIR}/targets/saturn/runtime/saturn_m68k.c)
        add_executable(saturn_r6_test tests/saturn_r6_test.c r6/port_table.c r6/port_code_1.c r6/port_sound.c r6/port_dsp.c
            ${saturn_r6_runtime})
        target_include_directories(saturn_r6_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/targets/saturn/runtime ${CMAKE_CURRENT_SOURCE_DIR}/targets/m68k/runtime)
        target_compile_definitions(saturn_r6_test PRIVATE
            SATURN_PORT=1 SATURN_PORT_TEST=1 SATURN_NATIVE_SYNC=1 SATURN_SLAVE_THREAD=1)
        target_link_options(saturn_r6_test PRIVATE "-Wl,--allow-multiple-definition")
        target_link_libraries(saturn_r6_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_r6 COMMAND saturn_r6_test
            ${CMAKE_CURRENT_BINARY_DIR}/r6/port_code_1.c ${CMAKE_CURRENT_BINARY_DIR}/r6/port_waits.txt
            ${CMAKE_CURRENT_BINARY_DIR}/r6/port_sound.c ${CMAKE_CURRENT_BINARY_DIR}/r6/pilot.bin)
        # R7: two contents at one PC, unknown indirect target, strict fallback and miss rows
        add_custom_command(OUTPUT r7/rows.txt r7/pilot.bin
            COMMAND ${CMAKE_COMMAND} -E make_directory r7
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_r7_rows.py r7/rows.txt r7/pilot.bin
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_r7_rows.py)
        add_custom_command(OUTPUT r7/port_table.c r7/port_code_1.c r7/port_waits.txt
            COMMAND saturn_emit_port r7 r7/rows.txt
            DEPENDS saturn_emit_port r7/rows.txt)
        add_executable(saturn_r7_test tests/saturn_r7_test.c r7/port_table.c r7/port_code_1.c ${saturn_port_runtime})
        target_compile_definitions(saturn_r7_test PRIVATE SATURN_PORT=1 SATURN_PORT_TEST=1 SATURN_NATIVE_SYNC=1)
        target_link_options(saturn_r7_test PRIVATE "-Wl,--allow-multiple-definition")
        target_link_libraries(saturn_r7_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_r7 COMMAND saturn_r7_test
            ${CMAKE_CURRENT_BINARY_DIR}/r7/port_code_1.c ${CMAKE_CURRENT_BINARY_DIR}/r7/pilot.bin
            ${CMAKE_CURRENT_BINARY_DIR}/r7/miss.txt)
        add_custom_command(OUTPUT r7_replay/port_table.c r7_replay/port_code_1.c r7_replay/port_waits.txt
            r7_replay/port_sound.c r7_replay/port_dsp.c
            COMMAND ${CMAKE_COMMAND} -E make_directory r7_replay
            COMMAND $<TARGET_FILE:saturn_r7_test> ${CMAKE_CURRENT_BINARY_DIR}/r7/port_code_1.c
                ${CMAKE_CURRENT_BINARY_DIR}/r7/pilot.bin ${CMAKE_CURRENT_BINARY_DIR}/r7_replay/miss.txt
            COMMAND saturn_emit_port r7_replay r7/rows.txt r7_replay/miss.txt
            DEPENDS saturn_r7_test saturn_emit_port r7/rows.txt r7/pilot.bin)
        add_executable(saturn_r7_replay_test tests/saturn_r7_replay_test.c r7_replay/port_table.c r7_replay/port_code_1.c
            ${saturn_port_runtime})
        target_compile_definitions(saturn_r7_replay_test PRIVATE SATURN_PORT=1 SATURN_PORT_TEST=1 SATURN_NATIVE_SYNC=1)
        target_link_options(saturn_r7_replay_test PRIVATE "-Wl,--allow-multiple-definition")
        target_link_libraries(saturn_r7_replay_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_r7_replay COMMAND saturn_r7_replay_test
            ${CMAKE_CURRENT_BINARY_DIR}/r7_replay/port_code_1.c ${CMAKE_CURRENT_BINARY_DIR}/r7/pilot.bin)
        # the bus fast paths against the byte path: as the port and as the interpreter
        add_executable(saturn_bus_port_test tests/saturn_bus_test.c port/port_table.c port/port_code_1.c ${saturn_port_runtime})
        target_compile_definitions(saturn_bus_port_test PRIVATE SATURN_PORT=1 SATURN_PORT_TEST=1)
        target_link_options(saturn_bus_port_test PRIVATE "-Wl,--allow-multiple-definition")
        target_link_libraries(saturn_bus_port_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_bus_port COMMAND saturn_bus_port_test)
        add_executable(saturn_bus_test tests/saturn_bus_test.c)
        target_link_libraries(saturn_bus_test PRIVATE m0boy_saturn_runtime)
        add_test(NAME saturn_bus COMMAND saturn_bus_test)
        # the generated C and its machine code: a translation, no interpreter behind it
        find_program(OBJDUMP_FOR_TESTS objdump)
        if(OBJDUMP_FOR_TESTS)
            add_test(NAME saturn_port_audit COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/saturn_port_audit.py
                ${CMAKE_CURRENT_BINARY_DIR}/port/port_code_1.c $<TARGET_FILE:saturn_port_test>)
        endif()
        # the sound 68000: generated C against the interpreter, the state after each instruction
        add_custom_command(OUTPUT sound/port_sound.c
            DEPENDS saturn_emit_port tests/saturn_sound_rows.py
            COMMAND ${CMAKE_COMMAND} -E make_directory sound
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_sound_rows.py > sound/rows.txt
            COMMAND saturn_emit_port sound sound/rows.txt)
        add_executable(saturn_sound_test tests/saturn_sound_test.c sound/port_sound.c)
        target_include_directories(saturn_sound_test PRIVATE targets/m68k/runtime targets/saturn/runtime)
        add_test(NAME saturn_sound COMMAND saturn_sound_test)
    endif()
    add_executable(saturn_mix_test tests/saturn_mix_test.c)
    target_link_libraries(saturn_mix_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_mix COMMAND saturn_mix_test)
    add_executable(saturn_state_test tests/saturn_state_test.c)
    target_link_libraries(saturn_state_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_state COMMAND saturn_state_test)
    add_executable(saturn_state_dump_test tests/saturn_state_dump_test.c)
    target_link_libraries(saturn_state_dump_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_state_dump COMMAND saturn_state_dump_test)
    # the drive as it was, then SATURN_CD_SPEED=8
    add_executable(saturn_cd_speed_test tests/saturn_cd_speed_test.c)
    target_link_libraries(saturn_cd_speed_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_cd_speed_1 COMMAND saturn_cd_speed_test 1)
    add_test(NAME saturn_cd_speed_8 COMMAND saturn_cd_speed_test 8)
    set_tests_properties(saturn_cd_speed_8 PROPERTIES ENVIRONMENT SATURN_CD_SPEED=8)
    # the BIOS services: published table, end of the security code, SCU dispatcher
    add_executable(saturn_hle_test tests/saturn_hle_test.c)
    target_link_libraries(saturn_hle_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_hle COMMAND saturn_hle_test)
    # the voices rendered by blocks against one sample at a time
    add_executable(saturn_voice_test tests/saturn_voice_test.c)
    target_link_libraries(saturn_voice_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_voice COMMAND saturn_voice_test)
    # VDP1 rows drawn directly against the loop that handles any of them, and against the time alone
    add_executable(saturn_vdp1_row_test tests/saturn_vdp1_row_test.c)
    target_link_libraries(saturn_vdp1_row_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_vdp1_row COMMAND saturn_vdp1_row_test)
    # VDP1 behaviour taken from the Sega manual (MSB ON, Gouraud modes and lines, registers)
    add_executable(saturn_vdp1_manual_test tests/saturn_vdp1_manual_test.c)
    target_link_libraries(saturn_vdp1_manual_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_vdp1_manual_mon COMMAND saturn_vdp1_manual_test mon)
    add_test(NAME saturn_vdp1_manual_gouraud COMMAND saturn_vdp1_manual_test gouraud)
    add_test(NAME saturn_vdp1_manual_lines COMMAND saturn_vdp1_manual_test lines)
    add_test(NAME saturn_vdp1_manual_registers COMMAND saturn_vdp1_manual_test registers)
    add_test(NAME saturn_vdp1_manual_edsr COMMAND saturn_vdp1_manual_test edsr)
    if(TARGET saturn_pack)
        # a made-up disc compressed, read back, played, damaged
        add_executable(saturn_pack_test tests/saturn_pack_test.c)
        target_link_libraries(saturn_pack_test PRIVATE m0boy_saturn_runtime m)
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/saturn_pack_files")
        add_test(NAME saturn_pack COMMAND saturn_pack_test $<TARGET_FILE:saturn_pack>
            WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/saturn_pack_files")
    endif()
    add_executable(saturn_dsp_test tests/saturn_dsp_test.c)
    target_link_libraries(saturn_dsp_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_dsp COMMAND saturn_dsp_test)
    # effect programs as C against the interpreter
    add_executable(saturn_dsp_emit tests/saturn_dsp_emit.cpp)
    target_link_libraries(saturn_dsp_emit PRIVATE m0boy_saturn_runtime)
    add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/saturn_dsp_programs.c"
        COMMAND saturn_dsp_emit "${CMAKE_CURRENT_BINARY_DIR}/saturn_dsp_programs.c" DEPENDS saturn_dsp_emit VERBATIM)
    add_executable(saturn_files_test tests/saturn_files_test.c)
    target_link_libraries(saturn_files_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_files COMMAND saturn_files_test)
    add_executable(saturn_uses_test tests/saturn_uses_test.c)
    target_link_libraries(saturn_uses_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_uses COMMAND saturn_uses_test)
    add_executable(saturn_dsp_port_test tests/saturn_dsp_port_test.c "${CMAKE_CURRENT_BINARY_DIR}/saturn_dsp_programs.c")
    target_link_libraries(saturn_dsp_port_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_dsp_port COMMAND saturn_dsp_port_test)
    add_executable(saturn_overclock_test tests/saturn_overclock_test.c)
    target_link_libraries(saturn_overclock_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_overclock COMMAND saturn_overclock_test)
    add_executable(saturn_vdp1_interlace_test tests/saturn_vdp1_interlace_test.c)
    target_link_libraries(saturn_vdp1_interlace_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_vdp1_interlace COMMAND saturn_vdp1_interlace_test)
    add_executable(saturn_vdp2_effects_test tests/saturn_vdp2_effects_test.c)
    target_link_libraries(saturn_vdp2_effects_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_vdp2_effects COMMAND saturn_vdp2_effects_test)
    # SATURN_TEXDUMP: the textures of the six colour modes, written once
    add_executable(saturn_texdump_test tests/saturn_texdump_test.c)
    target_link_libraries(saturn_texdump_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_texdump COMMAND saturn_texdump_test)
    add_executable(saturn_sound_cpu_test tests/saturn_sound_cpu_test.c)
    target_link_libraries(saturn_sound_cpu_test PRIVATE m0boy_saturn_runtime)
    add_test(NAME saturn_sound_cpu COMMAND saturn_sound_cpu_test)
    if(TARGET m0boy_saturn_vulkan)
        # random VDP1 lists, software against Vulkan; skipped without a Vulkan device
        add_executable(saturn_smooth_test tests/saturn_smooth_test.c)
        target_link_libraries(saturn_smooth_test PRIVATE m0boy_saturn_vulkan)
        add_test(NAME saturn_smooth COMMAND saturn_smooth_test)
        add_executable(saturn_vdp1_gpu_test tests/saturn_vdp1_gpu_test.c)
        target_link_libraries(saturn_vdp1_gpu_test PRIVATE m0boy_saturn_vulkan m)
        add_test(NAME saturn_vdp1_gpu COMMAND saturn_vdp1_gpu_test)
        set_tests_properties(saturn_vdp1_gpu PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(saturn_vdp2_gpu_test tests/saturn_vdp2_gpu_test.c)
        target_link_libraries(saturn_vdp2_gpu_test PRIVATE m0boy_saturn_vulkan)
        add_test(NAME saturn_vdp2_gpu COMMAND saturn_vdp2_gpu_test)
        set_tests_properties(saturn_vdp2_gpu PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(saturn_deinterlace_test tests/saturn_deinterlace_test.c)
        target_link_libraries(saturn_deinterlace_test PRIVATE m0boy_saturn_vulkan)
        add_test(NAME saturn_deinterlace COMMAND saturn_deinterlace_test)
        set_tests_properties(saturn_deinterlace PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(saturn_tvmr_test tests/saturn_tvmr_test.c)
        target_link_libraries(saturn_tvmr_test PRIVATE m0boy_saturn_vulkan)
        add_test(NAME saturn_tvmr COMMAND saturn_tvmr_test)
        set_tests_properties(saturn_tvmr PROPERTIES SKIP_RETURN_CODE 77)
        add_test(NAME saturn_vdp2_gpu_fixed COMMAND saturn_vdp2_gpu_test 10 101)   # a shader compiled for each scene
        set_tests_properties(saturn_vdp2_gpu_fixed PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "SATURN_FIXED=now")
        add_test(NAME saturn_vdp1_gpu_large COMMAND saturn_vdp1_gpu_test 60)
        set_tests_properties(saturn_vdp1_gpu_large PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT SATURN_SCALE=3)
        add_test(NAME saturn_vdp1_gpu_wide COMMAND saturn_vdp1_gpu_test 60)
        set_tests_properties(saturn_vdp1_gpu_wide PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "SATURN_SCALE=2;SATURN_WIDE=16:9")
        add_test(NAME saturn_vdp1_gpu_mesh COMMAND saturn_vdp1_gpu_test 60)
        set_tests_properties(saturn_vdp1_gpu_mesh PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "SATURN_SCALE=3;SATURN_MESH=alpha;SATURN_SMOOTH=1")
        add_test(NAME saturn_vdp1_gpu_quality COMMAND saturn_vdp1_gpu_test 30)
        set_tests_properties(saturn_vdp1_gpu_quality PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "SATURN_SCALE=auto;SATURN_FILTER=1;SATURN_WIDE=16:9;SATURN_SMOOTH=1")
        add_test(NAME saturn_vdp1_gpu_smooth COMMAND saturn_vdp1_gpu_test 60)
        set_tests_properties(saturn_vdp1_gpu_smooth PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "SATURN_SMOOTH=1;SATURN_WIDE=16:9")
    endif()
    add_executable(ws_uart_test targets/wonderswan/tests/ws_uart_test.c)
    target_link_libraries(ws_uart_test PRIVATE m0boy_ws_runtime)
    add_test(NAME wonderswan_uart COMMAND ws_uart_test)
    add_executable(ws_cpu_test targets/wonderswan/tests/ws_cpu_test.c)
    target_link_libraries(ws_cpu_test PRIVATE m0boy_ws_runtime)
    add_test(NAME wonderswan_cpu COMMAND ws_cpu_test)
    add_executable(ws_rtc_test targets/wonderswan/tests/ws_rtc_test.c)
    target_link_libraries(ws_rtc_test PRIVATE m0boy_ws_runtime)
    add_test(NAME wonderswan_rtc COMMAND ws_rtc_test)
    add_executable(ws_mapper_test targets/wonderswan/tests/ws_mapper_test.c)
    target_link_libraries(ws_mapper_test PRIVATE m0boy_ws_runtime)
    add_test(NAME wonderswan_mapper COMMAND ws_mapper_test)
    # the word-at-a-time VDP renderer against the per-pixel one
    add_library(md_video_scalar OBJECT targets/megadrive/runtime/md_full_video.c)
    target_compile_definitions(md_video_scalar PRIVATE MD_VIDEO_SWAR=0
        md_full_render_line=md_scalar_render_line md_full_render_line565=md_scalar_render_line565
        md_full_render_line565_ctx=md_scalar_render_line565_ctx md_full_render=md_scalar_render
        md_full_line_ctx=md_scalar_line_ctx)
    target_include_directories(md_video_scalar PRIVATE $<TARGET_PROPERTY:m0boy_md_video,INCLUDE_DIRECTORIES>)
    add_executable(md_render_test targets/megadrive/tests/md_render_test.c targets/megadrive/runtime/md_full_video.c
        $<TARGET_OBJECTS:md_video_scalar>)
    target_include_directories(md_render_test PRIVATE $<TARGET_PROPERTY:m0boy_md_video,INCLUDE_DIRECTORIES>)
    add_test(NAME megadrive_render COMMAND md_render_test)
    if(TARGET m0boy_vk)
        # synthetic frames, software against Vulkan; skipped without a Vulkan device
        add_executable(ws_vulkan_test targets/wonderswan/tests/ws_vulkan_test.c)
        add_dependencies(ws_vulkan_test m0boy_ws_shaders)
        target_include_directories(ws_vulkan_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(ws_vulkan_test PRIVATE m0boy_ws_runtime_video m0boy_vk)
        add_test(NAME wonderswan_vulkan COMMAND ws_vulkan_test)
        set_tests_properties(wonderswan_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(sg_vulkan_test targets/sg1000/tests/sg_vulkan_test.c)
        add_dependencies(sg_vulkan_test m0boy_sg_shaders)
        target_include_directories(sg_vulkan_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(sg_vulkan_test PRIVATE m0boy_sg1000_runtime_video m0boy_vk)
        add_test(NAME sg1000_vulkan COMMAND sg_vulkan_test)
        set_tests_properties(sg1000_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(gg_vulkan_test targets/gamegear/tests/gg_vulkan_test.c)
        add_dependencies(gg_vulkan_test m0boy_gg_shaders)
        target_include_directories(gg_vulkan_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(gg_vulkan_test PRIVATE m0boy_gg_runtime_video m0boy_vk)
        add_test(NAME gamegear_vulkan COMMAND gg_vulkan_test)
        set_tests_properties(gamegear_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(sms_vulkan_test targets/gamegear/tests/gg_vulkan_test.c)
        add_dependencies(sms_vulkan_test m0boy_gg_shaders)
        target_include_directories(sms_vulkan_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(sms_vulkan_test PRIVATE m0boy_sms_runtime_video m0boy_vk)
        add_test(NAME mastersystem_vulkan COMMAND sms_vulkan_test)
        set_tests_properties(mastersystem_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(msx_vulkan_test targets/sg1000/tests/msx_vulkan_test.c)
        add_dependencies(msx_vulkan_test m0boy_sg_shaders)
        target_include_directories(msx_vulkan_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(msx_vulkan_test PRIVATE m0boy_msx_runtime_video m0boy_vk)
        add_test(NAME msx_vulkan COMMAND msx_vulkan_test)
        set_tests_properties(msx_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        foreach(bench IN ITEMS nes:nes pce:pce ws:ws sg:sg msx:sg gg:gg sms:gg ngp:ngp) # bench:shader
            string(REPLACE ":" ";" bench "${bench}")
            list(GET bench 0 sys)
            list(GET bench 1 shader)
            add_dependencies(${sys}_video_bench m0boy_${shader}_shaders)
            target_compile_definitions(${sys}_video_bench PRIVATE M0BOY_BENCH_VULKAN=1)
            target_include_directories(${sys}_video_bench PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
            target_link_libraries(${sys}_video_bench PRIVATE m0boy_vk)
        endforeach()
        add_executable(nes_vulkan_test targets/nes/tests/nes_vulkan_test.c)
        add_dependencies(nes_vulkan_test m0boy_nes_shaders)
        target_include_directories(nes_vulkan_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(nes_vulkan_test PRIVATE m0boy_nes_runtime_video m0boy_vk)
        add_test(NAME nes_vulkan COMMAND nes_vulkan_test)
        set_tests_properties(nes_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(pce_vulkan_test targets/pce/tests/pce_vulkan_test.c)
        add_dependencies(pce_vulkan_test m0boy_pce_shaders)
        target_include_directories(pce_vulkan_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(pce_vulkan_test PRIVATE m0boy_pce_runtime_video m0boy_vk)
        add_test(NAME pce_vulkan COMMAND pce_vulkan_test)
        set_tests_properties(pce_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(ngp_vulkan_test targets/ngp/tests/ngp_vulkan_test.c)
        add_dependencies(ngp_vulkan_test m0boy_ngp_shaders)
        target_include_directories(ngp_vulkan_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(ngp_vulkan_test PRIVATE m0boy_ngp_runtime_video m0boy_vk)
        add_test(NAME ngp_vulkan COMMAND ngp_vulkan_test)
        set_tests_properties(ngp_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_dependencies(md_video_bench m0boy_md_shaders)
        target_compile_definitions(md_video_bench PRIVATE M0BOY_BENCH_VULKAN=1)
        target_include_directories(md_video_bench PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(md_video_bench PRIVATE m0boy_vk)
        add_dependencies(neogeo_video_bench m0boy_neogeo_shaders)
        target_compile_definitions(neogeo_video_bench PRIVATE M0BOY_BENCH_VULKAN=1)
        target_include_directories(neogeo_video_bench PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(neogeo_video_bench PRIVATE m0boy_vk)
        add_executable(md_vulkan_test targets/megadrive/tests/md_vulkan_test.c)
        add_dependencies(md_vulkan_test m0boy_md_shaders)
        target_include_directories(md_vulkan_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(md_vulkan_test PRIVATE m0boy_md_video m0boy_vk)
        add_test(NAME megadrive_vulkan COMMAND md_vulkan_test)
        set_tests_properties(megadrive_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(snes_vulkan_test targets/snes/tests/snes_vulkan_test.c)
        add_dependencies(snes_vulkan_test m0boy_snes_shaders)
        target_include_directories(snes_vulkan_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(snes_vulkan_test PRIVATE m0boy_snes_video m0boy_vk)
        add_test(NAME snes_vulkan COMMAND snes_vulkan_test)
        set_tests_properties(snes_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(neogeo_vulkan_test targets/neogeo/tests/neogeo_vulkan_test.c)
        add_dependencies(neogeo_vulkan_test m0boy_neogeo_shaders)
        target_include_directories(neogeo_vulkan_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(neogeo_vulkan_test PRIVATE m0boy_neogeo_video m0boy_vk)
        add_test(NAME neogeo_vulkan COMMAND neogeo_vulkan_test)
        set_tests_properties(neogeo_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(gba_vulkan_test targets/gba/tests/gba_vulkan_test.c)
        add_dependencies(gba_vulkan_test m0boy_gba_shaders)
        target_include_directories(gba_vulkan_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(gba_vulkan_test PRIVATE m0boy_gba_video m0boy_vk)
        add_test(NAME gba_vulkan COMMAND gba_vulkan_test)
        set_tests_properties(gba_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(gp32_vulkan_test targets/gp32/tests/gp32_vulkan_test.c targets/gp32/video/gp32_capture.c)
        add_dependencies(gp32_vulkan_test m0boy_gp32_shaders)
        target_include_directories(gp32_vulkan_test PRIVATE targets/gp32/video "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(gp32_vulkan_test PRIVATE m0_s3c2400 m0boy_vk m)
        add_test(NAME gp32_vulkan COMMAND gp32_vulkan_test)
        set_tests_properties(gp32_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        file(GLOB M0_GB_RUNTIME_SOURCES "${PROJECT_SOURCE_DIR}/targets/meta/runtime/gbl_*.c")
        add_library(m0boy_gb_runtime_video STATIC EXCLUDE_FROM_ALL ${M0_GB_RUNTIME_SOURCES}
            targets/meta/video/gb_capture.c targets/common/video/m0_vcapture.c)
        target_include_directories(m0boy_gb_runtime_video PUBLIC "${PROJECT_SOURCE_DIR}/targets/meta/runtime"
            "${PROJECT_SOURCE_DIR}/targets/meta/video" "${PROJECT_SOURCE_DIR}/targets/common/video"
            "${PROJECT_SOURCE_DIR}/targets/common/runtime"
            "${PROJECT_SOURCE_DIR}/targets/meta/tests/config")
        target_compile_definitions(m0boy_gb_runtime_video PUBLIC GB_VIDEO_CAPTURE=1)
        add_executable(gb_vulkan_test targets/meta/tests/gb_vulkan_test.c)
        add_dependencies(gb_vulkan_test m0boy_gb_shaders)
        target_include_directories(gb_vulkan_test PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video"
            "${PROJECT_SOURCE_DIR}/targets/meta/runtime"
            "${PROJECT_SOURCE_DIR}/targets/meta/tests/config")
        target_link_libraries(gb_vulkan_test PRIVATE m0boy_gb_runtime_video m0boy_vk)
        add_test(NAME gameboy_vulkan COMMAND gb_vulkan_test)
        set_tests_properties(gameboy_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_library(m0boy_gb_runtime_video_cgb STATIC EXCLUDE_FROM_ALL ${M0_GB_RUNTIME_SOURCES}
            targets/meta/video/gb_capture.c targets/common/video/m0_vcapture.c)
        target_include_directories(m0boy_gb_runtime_video_cgb PUBLIC "${PROJECT_SOURCE_DIR}/targets/meta/runtime"
            "${PROJECT_SOURCE_DIR}/targets/meta/video" "${PROJECT_SOURCE_DIR}/targets/common/video"
            "${PROJECT_SOURCE_DIR}/targets/common/runtime"
            "${PROJECT_SOURCE_DIR}/targets/meta/tests/config")
        target_compile_definitions(m0boy_gb_runtime_video_cgb PUBLIC GB_VIDEO_CAPTURE=1 GBL_CGB=1)
        add_executable(gb_cgb_vulkan_test targets/meta/tests/gb_vulkan_test.c)
        add_dependencies(gb_cgb_vulkan_test m0boy_gb_shaders)
        target_include_directories(gb_cgb_vulkan_test PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video"
            "${PROJECT_SOURCE_DIR}/targets/meta/runtime"
            "${PROJECT_SOURCE_DIR}/targets/meta/tests/config")
        target_compile_definitions(gb_cgb_vulkan_test PRIVATE GBL_CGB=1 GB_VIDEO_CAPTURE=1)
        target_link_libraries(gb_cgb_vulkan_test PRIVATE m0boy_gb_runtime_video_cgb m0boy_vk)
        add_test(NAME gameboy_cgb_vulkan COMMAND gb_cgb_vulkan_test)
        set_tests_properties(gameboy_cgb_vulkan PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(gb_video_bench EXCLUDE_FROM_ALL targets/meta/tests/gb_video_bench.c)
        target_include_directories(gb_video_bench PRIVATE "${PROJECT_SOURCE_DIR}/targets/meta/runtime"
            "${PROJECT_SOURCE_DIR}/targets/meta/video" "${PROJECT_SOURCE_DIR}/targets/common/video"
            "${PROJECT_SOURCE_DIR}/targets/meta/tests/config")
        target_link_libraries(gb_video_bench PRIVATE m0boy_gb_runtime_video)
        add_executable(gb_cgb_video_bench EXCLUDE_FROM_ALL targets/meta/tests/gb_video_bench.c)
        target_include_directories(gb_cgb_video_bench PRIVATE "${PROJECT_SOURCE_DIR}/targets/meta/runtime"
            "${PROJECT_SOURCE_DIR}/targets/meta/video" "${PROJECT_SOURCE_DIR}/targets/common/video"
            "${PROJECT_SOURCE_DIR}/targets/meta/tests/config")
        target_compile_definitions(gb_cgb_video_bench PRIVATE GBL_CGB=1)
        target_link_libraries(gb_cgb_video_bench PRIVATE m0boy_gb_runtime_video_cgb)
        foreach(bench IN ITEMS gb_video_bench gb_cgb_video_bench)
            add_dependencies(${bench} m0boy_gb_shaders)
            target_compile_definitions(${bench} PRIVATE M0BOY_BENCH_VULKAN=1)
            target_include_directories(${bench} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
            target_link_libraries(${bench} PRIVATE m0boy_vk)
        endforeach()
        add_dependencies(snes_video_bench m0boy_snes_shaders)
        target_compile_definitions(snes_video_bench PRIVATE M0BOY_BENCH_VULKAN=1)
        target_include_directories(snes_video_bench PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/targets/common/video")
        target_link_libraries(snes_video_bench PRIVATE m0boy_vk)
    endif()
    add_executable(ws_color_test targets/wonderswan/tests/ws_color_test.c)
    target_link_libraries(ws_color_test PRIVATE m0boy_ws_runtime)
    add_test(NAME wonderswan_color COMMAND ws_color_test)
    add_executable(test_snes_runtime tests/test_snes_runtime.c
        targets/snes/runtime/snes.c targets/snes/runtime/snes_cpu.c targets/snes/runtime/snes_ppu.c targets/snes/runtime/snes_smp.c targets/snes/runtime/snes_dsp.c targets/snes/runtime/snes_dsp1.c targets/snes/runtime/snes_fx.c targets/snes/runtime/snes_sa1.c targets/snes/runtime/snes_sdd1.c
        targets/snes/runtime/snes_spc7110.c targets/snes/runtime/snes_obc1.c targets/snes/runtime/snes_rtc.c targets/snes/runtime/snes_upd.c targets/snes/runtime/snes_cx4.c)
    target_compile_definitions(test_snes_runtime PRIVATE SNES_TRACE=1)
    target_link_libraries(test_snes_runtime PRIVATE m)
    add_test(NAME snes_runtime_bus_interrupt COMMAND test_snes_runtime)
    get_target_property(_snes_test_sources test_snes_runtime SOURCES)
    add_executable(test_snes_runtime_port ${_snes_test_sources})
    target_compile_definitions(test_snes_runtime_port PRIVATE SNES_TRACE=1 SNES_PORT=1)
    target_link_libraries(test_snes_runtime_port PRIVATE m)
    add_test(NAME snes_runtime_port COMMAND test_snes_runtime_port)
    add_executable(test_native_code tests/test_native_code.c)
    target_compile_options(test_native_code PRIVATE -UNDEBUG)
    add_test(NAME native_code_profile_store COMMAND test_native_code "${CMAKE_CURRENT_BINARY_DIR}/native_code.bin")
    add_executable(test_m0plus_cpu tests/test_m0plus_cpu.c)
    target_link_libraries(test_m0plus_cpu PRIVATE m0boy_m0plus_runtime)
    add_test(NAME m0plus_cpu_core COMMAND test_m0plus_cpu)
    add_executable(test_lpc11u68 tests/test_lpc11u68.c)
    target_link_libraries(test_lpc11u68 PRIVATE m0boy_m0plus_runtime)
    add_test(NAME lpc11u68_board COMMAND test_lpc11u68)
    add_executable(test_samd21_clocks tests/test_samd21_clocks.c)
    target_link_libraries(test_samd21_clocks PRIVATE m0boy_m0plus_runtime)
    add_test(NAME samd21_clocks COMMAND test_samd21_clocks)
    add_executable(test_m0_sdcard tests/test_m0_sdcard.c)
    target_link_libraries(test_m0_sdcard PRIVATE m0boy_m0plus_runtime)
    add_test(NAME m0_sdcard COMMAND test_m0_sdcard)
    add_executable(test_samd21_board tests/test_samd21_board.c)
    target_link_libraries(test_samd21_board PRIVATE m0boy_m0plus_runtime)
    add_test(NAME samd21_board COMMAND test_samd21_board)
    add_executable(test_lpc11u68_board tests/test_lpc11u68_board.c)
    target_link_libraries(test_lpc11u68_board PRIVATE m0boy_m0plus_runtime)
    add_test(NAME lpc11u68_devices COMMAND test_lpc11u68_board)
    add_executable(test_explore tests/test_explore.c)
    target_include_directories(test_explore PRIVATE targets/common/host)
    add_test(NAME common_explorer_checkpoints COMMAND test_explore)
    add_executable(test_rom_storage tests/test_rom_storage.cpp)
    target_link_libraries(test_rom_storage PRIVATE m0boy_rom_storage)
    target_include_directories(test_rom_storage PRIVATE targets/common/runtime)
    add_test(NAME common_rom_storage_codecs COMMAND test_rom_storage)
    add_executable(rom_codec_bench_data tests/rom_codec_bench_data.cpp)
    target_link_libraries(rom_codec_bench_data PRIVATE m0boy_rom_storage)
    if(NOT Python3_EXECUTABLE)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
    endif()
    # external 6502 corpus (nestest.nes through M0BOY_NES_CORPUS, never in the tree)
    add_test(NAME nes_reference_corpus
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/nes_corpus.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/nes_corpus")
    set_tests_properties(nes_reference_corpus PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
    foreach(nes_diff_target nrom uxrom)
        if(nes_diff_target STREQUAL "nrom")
            set(nes_diff_seed 1)
        else()
            set(nes_diff_seed 2)
        endif()
        add_test(NAME nes_diff_${nes_diff_target}
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/nes_diff.py"
                    "$<TARGET_FILE:m0recomp>" --target ${nes_diff_target}
                    --seed ${nes_diff_seed}
                    --work "${CMAKE_CURRENT_BINARY_DIR}/nes_diff_${nes_diff_target}")
        set_tests_properties(nes_diff_${nes_diff_target} PROPERTIES TIMEOUT 1800
            LABELS conformance ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    endforeach()
    add_test(NAME nes_fidelity_boundaries
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/nes_fidelity.py"
                "$<TARGET_FILE:m0recomp>" --work "${CMAKE_CURRENT_BINARY_DIR}/nes_fidelity")
    set_tests_properties(nes_fidelity_boundaries PROPERTIES TIMEOUT 1200 LABELS conformance
        ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    add_test(NAME nes_irq_flags
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/nes_irq_flags.py"
                "$<TARGET_FILE:m0recomp>" --work "${CMAKE_CURRENT_BINARY_DIR}/nes_irq_flags")
    set_tests_properties(nes_irq_flags PROPERTIES TIMEOUT 600 LABELS conformance
        ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    # a Saturn disc nobody has run: its code is found from its first program alone
    add_test(NAME saturn_unseen_disc COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/saturn_unseen_disc_test.py "$<TARGET_FILE:m0recomp>")
    add_test(NAME snes_fidelity
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/snes_fidelity.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/snes_fidelity")
    set_tests_properties(snes_fidelity PROPERTIES TIMEOUT 600)
    add_test(NAME snes_native_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_snes_e2e.py"
                "$<TARGET_FILE:m0recomp>")
    add_test(NAME snes_recompilation_total
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_snes_recomp.py"
                "$<TARGET_FILE:m0recomp>")
    add_test(NAME snes_deadline
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_snes_deadline.py"
                "$<TARGET_FILE:m0recomp>")
    add_test(NAME snes_audio
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_snes_audio.py"
                "$<TARGET_FILE:m0recomp>")
    set_tests_properties(snes_recompilation_total snes_deadline snes_audio PROPERTIES TIMEOUT 300)
    add_executable(ngp_fidelity_test targets/ngp/tests/ngp_fidelity_test.c targets/ngp/runtime/ngp.c
        targets/ngp/runtime/ngp_cpu.c targets/ngp/runtime/ngp_gfx.c targets/ngp/runtime/ngp_psg.c
        targets/ngp/runtime/ngp_z80.c targets/ngp/runtime/ngp_bios.c targets/sg1000/runtime/z80.c)
    target_include_directories(ngp_fidelity_test PRIVATE targets/ngp/runtime targets/sg1000/runtime)
    add_test(NAME ngp_fidelity_test COMMAND ngp_fidelity_test)
    add_test(NAME ngp_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_ngp_e2e.py"
                "$<TARGET_FILE:m0recomp>")
    add_test(NAME wonderswan_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_ws_e2e.py"
                "$<TARGET_FILE:m0recomp>")
    set_tests_properties(wonderswan_end_to_end PROPERTIES TIMEOUT 300)
    add_test(NAME wonderswan_random
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_ws_random.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/ws_random" 3)
    set_tests_properties(wonderswan_random PROPERTIES TIMEOUT 1800)
    add_test(NAME gb_port_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_gb_port.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/gb_port_e2e")
    add_test(NAME nes_port_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_nes_port.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/nes_port_e2e")
    add_test(NAME sms_port_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_sms_port.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/sms_port_e2e")
    add_test(NAME gg_port_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_gg_port.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/gg_port_e2e")
    add_test(NAME sg1000_port_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_sg1000_port.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/sg1000_port_e2e")
    add_test(NAME msx_port_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_msx_port.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/msx_port_e2e")
    add_test(NAME pce_port_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_pce_port.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/pce_port_e2e")
    add_test(NAME ngp_port_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_ngp_port.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/ngp_port_e2e")
    add_test(NAME snes_port_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_snes_port.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/snes_port_e2e")
    add_test(NAME md_port_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_md_port.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/md_port_e2e")
    add_test(NAME ng_port_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_ng_port.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/ng_port_e2e")
    add_test(NAME m0plus_native_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_m0plus_e2e.py"
                "$<TARGET_FILE:m0recomp>")
    add_test(NAME m0plus_random
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_m0plus_random.py"
                "$<TARGET_FILE:m0recomp>")
    set_tests_properties(m0plus_random PROPERTIES TIMEOUT 600)
    add_test(NAME dos_random
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_dos_random.py"
                "$<TARGET_FILE:m0recomp>")
    set_tests_properties(dos_random PROPERTIES TIMEOUT 600)
    add_test(NAME neogeo_z80_random
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_neogeo_z80_random.py"
                "$<TARGET_FILE:m0recomp>")
    set_tests_properties(neogeo_z80_random PROPERTIES TIMEOUT 600)
    add_test(NAME one_translator_per_processor
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_one_translator.py")
    add_test(NAME compile_batch_source_systems
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_compile_batch.py")
    add_executable(test_z80_execution tests/test_z80_execution.cpp)
    target_link_libraries(test_z80_execution PRIVATE m0boy_z80_runtime m0boy_cpu_z80)
    add_test(NAME z80_execution_reference COMMAND test_z80_execution)
    add_executable(test_z80_ram_code tests/test_z80_ram_code.cpp)
    target_link_libraries(test_z80_ram_code PRIVATE m0recomp_core)
    add_test(NAME z80_ram_code_limits COMMAND test_z80_ram_code)
    add_executable(test_z80_fast tests/test_z80_fast.c)
    target_link_libraries(test_z80_fast PRIVATE m0boy_z80_runtime)
    add_test(NAME z80_fast_path_against_reference COMMAND test_z80_fast)
    add_executable(test_z80_msx_wait tests/test_z80_msx_wait.c)
    target_link_libraries(test_z80_msx_wait PRIVATE m0boy_z80_runtime)
    target_compile_definitions(test_z80_msx_wait PRIVATE SG_MSX=1)
    add_test(NAME z80_msx_wait COMMAND test_z80_msx_wait)
    add_executable(test_z80_corpus tests/test_z80_corpus.cpp)
    target_link_libraries(test_z80_corpus PRIVATE m0boy_z80_runtime)
    add_test(NAME z80_reference_corpus
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_z80_reference.py"
                "$<TARGET_FILE:test_z80_corpus>")
    set_tests_properties(z80_reference_corpus PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 1800)
    foreach(z80_target sg1000 sms gg msx neogeo megadrive ngp)
        add_test(NAME z80_diff_${z80_target}
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/z80_diff.py"
                    "$<TARGET_FILE:m0recomp>" ${z80_target} --seed 1
                    --work "${CMAKE_CURRENT_BINARY_DIR}/z80_diff_${z80_target}")
        set_tests_properties(z80_diff_${z80_target} PROPERTIES TIMEOUT 1800 LABELS conformance
            ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    endforeach()
    foreach(z80_target sg1000 sms gg msx)
        add_test(NAME z80_fidelity_${z80_target}
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/z80_fidelity.py"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/z80_fidelity_${z80_target}"
                    "$<TARGET_FILE:m0recomp>" ${z80_target})
        set_tests_properties(z80_fidelity_${z80_target} PROPERTIES TIMEOUT 1800 LABELS conformance
            ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    endforeach()
    add_test(NAME z80_interrupt_modes
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/z80_interrupts.py"
                "$<TARGET_FILE:m0recomp>" --work "${CMAKE_CURRENT_BINARY_DIR}/z80_interrupts")
    set_tests_properties(z80_interrupt_modes PROPERTIES TIMEOUT 1800 LABELS conformance
        ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    add_test(NAME z80_branch_next COMMAND python3 "${PROJECT_SOURCE_DIR}/tests/z80_branch_next.py"
        "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/z80_branch_next")
    add_test(NAME z80_flag_wait COMMAND python3 "${PROJECT_SOURCE_DIR}/tests/z80_flag_wait.py"
        "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/z80_flag_wait")
    add_test(NAME z80_sound
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/z80_sound.py"
                "$<TARGET_FILE:m0recomp>" --work "${CMAKE_CURRENT_BINARY_DIR}/z80_sound")
    set_tests_properties(z80_sound PROPERTIES TIMEOUT 1800 LABELS conformance
        ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    add_test(NAME z80_ram_code
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/z80_ram_code.py"
                "$<TARGET_FILE:m0recomp>" --work "${CMAKE_CURRENT_BINARY_DIR}/z80_ram_code")
    set_tests_properties(z80_ram_code PROPERTIES TIMEOUT 1800 LABELS conformance
        ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    add_executable(test_sg1000_runtime tests/test_sg1000_runtime.c)
    target_link_libraries(test_sg1000_runtime PRIVATE m0boy_sg1000_runtime)
    add_test(NAME sg1000_runtime_devices COMMAND test_sg1000_runtime)
    # the Vectrex core: the run loop against the reference in lockstep
    add_executable(test_vectrex_core tests/test_vectrex_core.c
        targets/vectrex/runtime/vectrex.c targets/vectrex/runtime/m6809.c
        targets/vectrex/runtime/m6809_run.c targets/vectrex/runtime/via.c
        targets/vectrex/runtime/psg.c)
    add_test(NAME vectrex_core_smoke COMMAND test_vectrex_core)
    add_executable(test_gg_runtime tests/test_gg_runtime.c)
    target_link_libraries(test_gg_runtime PRIVATE m0boy_gg_runtime)
    add_test(NAME gg_sms_runtime_reference COMMAND test_gg_runtime)
    add_test(NAME korean150_native_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_korean150_e2e.py"
                --recompiler "$<TARGET_FILE:m0recomp>" --host "$<TARGET_FILE:gg_host>")
    set_tests_properties(korean150_native_end_to_end PROPERTIES TIMEOUT 300)
    add_test(NAME sg1000_native_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_sg1000_e2e.py"
                --recompiler "$<TARGET_FILE:m0recomp>" --host "$<TARGET_FILE:sg1000_host>")
    set_tests_properties(sg1000_native_end_to_end PROPERTIES TIMEOUT 300)
    add_test(NAME sg1000_generated_sources_reference
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_sg1000_golden.py"
                --recompiler "$<TARGET_FILE:m0recomp>" --host "$<TARGET_FILE:sg1000_host>")
    set_tests_properties(sg1000_generated_sources_reference PROPERTIES TIMEOUT 120)
    add_executable(test_msx_runtime tests/test_msx_runtime.c)
    target_link_libraries(test_msx_runtime PRIVATE m0boy_msx_runtime)
    add_test(NAME msx_native_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_msx_e2e.py"
                --recompiler "$<TARGET_FILE:m0recomp>" --host "$<TARGET_FILE:msx_host>"
                --runtime-test "$<TARGET_FILE:test_msx_runtime>")
    set_tests_properties(msx_native_end_to_end PROPERTIES TIMEOUT 300)
    add_test(NAME gg_native_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_gg_e2e.py"
                --recompiler "$<TARGET_FILE:m0recomp>" --host "$<TARGET_FILE:gg_host>")
    set_tests_properties(gg_native_end_to_end PROPERTIES TIMEOUT 300)
    add_test(NAME profile_search_generic
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_profile_search.py")
    set_tests_properties(profile_search_generic PROPERTIES TIMEOUT 120)
    # SG-1000, Game Gear, Master System on the ESPboy: generated projects and
    # the cartridge RAM saved in flash (mock flash).
    add_test(NAME sega_espboy_target
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_sega_espboy.py"
                --recompiler "$<TARGET_FILE:m0recomp>" --gg-host "$<TARGET_FILE:gg_host>"
                --sg-host "$<TARGET_FILE:sg1000_host>")
    set_tests_properties(sega_espboy_target PROPERTIES TIMEOUT 300)
    if(TARGET sg1000_play)
        add_executable(test_pc_frontend tests/test_pc_frontend.c targets/consoles/pc/pc_frontend.c)
        target_include_directories(test_pc_frontend PRIVATE targets/consoles/pc)
        target_link_libraries(test_pc_frontend PRIVATE SDL2::SDL2)
        add_test(NAME pc_frontend_controls_and_filter COMMAND test_pc_frontend)
        add_executable(test_sg1000_input tests/test_sg1000_input.c)
        target_include_directories(test_sg1000_input PRIVATE targets/sg1000/host)
        target_link_libraries(test_sg1000_input PRIVATE SDL2::SDL2)
        if(TARGET SDL2::SDL2main)
            target_link_libraries(test_sg1000_input PRIVATE SDL2::SDL2main)
        endif()
        add_test(NAME sg1000_keyboard_controls COMMAND test_sg1000_input)
        add_test(NAME sg1000_desktop_player
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_sg1000_player.py"
                    "$<TARGET_FILE:sg1000_play>" "$<TARGET_FILE:sg1000_host>")
    endif()
    if(TARGET m0boy_player)
        add_test(NAME player_save_states
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_player_state.py"
                    "$<TARGET_FILE:m0boy>")
    endif()
    add_test(NAME profile_rom_cache_simulation
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_romsim.py"
                "$<TARGET_FILE:m0romsim>" "$<TARGET_FILE:gg_host>")
    add_executable(test_pce_psg tests/test_pce_psg.c targets/pce/runtime/psg.c)
    target_include_directories(test_pce_psg PRIVATE targets/pce/runtime)
    add_test(NAME pce_psg_clock_and_balance COMMAND test_pce_psg)
    add_executable(test_pce_vdc tests/test_pce_vdc.c targets/pce/runtime/vdc.c)
    target_include_directories(test_pce_vdc PRIVATE targets/pce/runtime)
    add_test(NAME pce_vdc_render_and_vram COMMAND test_pce_vdc)
    add_executable(test_pce_hw tests/test_pce_hw.c targets/pce/runtime/pce.c
        targets/pce/runtime/huc6280.c targets/pce/runtime/vdc.c targets/pce/runtime/psg.c)
    target_include_directories(test_pce_hw PRIVATE targets/pce/runtime targets/common/runtime)
    add_test(NAME pce_hardware_behaviour COMMAND test_pce_hw)
    add_executable(test_neogeo_hw tests/test_neogeo_hw.c)
    target_link_libraries(test_neogeo_hw PRIVATE m0boy_neogeo_runtime)
    add_test(NAME neogeo_hardware_behaviour COMMAND test_neogeo_hw)
    add_executable(test_pc_input tests/test_pc_input.c)
    target_include_directories(test_pc_input PRIVATE targets/consoles/pc)
    add_test(NAME pc_input_scripts_and_recordings COMMAND test_pc_input)
    # the PC save states of m0_state.cpp: the plain file store, host side
    add_executable(test_pc_state tests/pc_state_check.cpp targets/common/platform/m0_state.cpp)
    target_include_directories(test_pc_state PRIVATE tests/pc_state_stub targets/common/platform)
    add_test(NAME pc_state_file_store COMMAND test_pc_state)
    if(TARGET sg1000_host)
        add_test(NAME profile_gm0_sessions
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_profile_sessions.py"
                    "$<TARGET_FILE:sg1000_host>")
    endif()
    if(TARGET SDL2::SDL2)
        add_executable(test_gm0_scs tests/test_gm0_scs.c targets/m0plus/gm0/aka.c)
        target_link_libraries(test_gm0_scs PRIVATE SDL2::SDL2 z m pthread)
        add_test(NAME gm0_scs COMMAND test_gm0_scs)
    endif()
    add_test(NAME nes_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_nes_e2e.py"
    )
    set_tests_properties(nes_end_to_end PROPERTIES TIMEOUT 300
        ENVIRONMENT "M0RECOMP=$<TARGET_FILE:m0recomp>")
    add_test(NAME nes_random
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_nes_random.py"
                --m0recomp "$<TARGET_FILE:m0recomp>")
    set_tests_properties(nes_random PROPERTIES TIMEOUT 600)
    add_test(NAME snes_random
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_snes_random.py"
                --m0recomp "$<TARGET_FILE:m0recomp>")
    set_tests_properties(snes_random PROPERTIES TIMEOUT 900)
    add_test(NAME snes_spx_random
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_snes_spx_random.py"
                --m0recomp "$<TARGET_FILE:m0recomp>")
    set_tests_properties(snes_spx_random PROPERTIES TIMEOUT 1800)
    add_test(NAME pce_random
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_pce_random.py"
                --m0recomp "$<TARGET_FILE:m0recomp>" --seeds 1,3,8)
    set_tests_properties(pce_random PROPERTIES TIMEOUT 900)
    add_test(NAME pce_fidelity
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/pce_fidelity.py"
                "$<TARGET_FILE:m0recomp>" "${CMAKE_CURRENT_BINARY_DIR}/pce_fidelity")
    set_tests_properties(pce_fidelity PROPERTIES TIMEOUT 600)
    add_test(NAME pce_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_pce_e2e.py"
    )
    set_tests_properties(pce_end_to_end PROPERTIES TIMEOUT 300
        ENVIRONMENT "M0RECOMP=$<TARGET_FILE:m0recomp>")
    add_test(NAME pce_cd_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_pce_cd_e2e.py"
    )
    set_tests_properties(pce_cd_end_to_end PROPERTIES TIMEOUT 300
        ENVIRONMENT "M0RECOMP=$<TARGET_FILE:m0recomp>")
    add_test(NAME vectrex_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_vectrex_e2e.py"
    )
    set_tests_properties(vectrex_end_to_end PROPERTIES TIMEOUT 600
        ENVIRONMENT "M0RECOMP=$<TARGET_FILE:m0recomp>")
    if(TARGET m0boy_p8n)
        add_test(NAME pico8_native_end_to_end
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_pico8_e2e.py"
                    --recompiler "$<TARGET_FILE:m0recomp>")
        set_tests_properties(pico8_native_end_to_end PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
    endif()
    add_executable(test_source_systems tests/test_source_systems.cpp)
    target_link_libraries(test_source_systems PRIVATE m0boy_frontends)
    add_test(NAME source_system_profiles COMMAND test_source_systems)
    add_executable(test_sm83_reader tests/test_sm83_reader.cpp)
    target_link_libraries(test_sm83_reader PRIVATE m0boy_cpu_sm83)
    add_test(NAME sm83_console_independent_reader COMMAND test_sm83_reader)
    add_executable(test_cpu_decoders tests/test_cpu_decoders.cpp)
    target_link_libraries(test_cpu_decoders PRIVATE m0boy_cpu_sm83 m0boy_cpu_z80 m0boy_cpu_6502)
    add_test(NAME sm83_z80_shared_encoding COMMAND test_cpu_decoders)
    add_test(NAME source_system_cli
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_source_cli.py"
                "$<TARGET_FILE:m0recomp>")
    if(UNIX)
        add_test(NAME gp32_native_end_to_end
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_gp32_native.py"
                    "$<TARGET_FILE:m0recomp>" "${PROJECT_SOURCE_DIR}")
        add_test(NAME gba_native_end_to_end
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_gba_native.py"
                    "$<TARGET_FILE:m0recomp>")
    endif()
    add_test(NAME megadrive_z80_native
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_md_z80.py"
                --recompiler "$<TARGET_FILE:m0recomp>")
    set_tests_properties(megadrive_z80_native PROPERTIES TIMEOUT 600)
    add_test(NAME megadrive_m68k_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_megadrive_e2e.py"
                "$<TARGET_FILE:m0recomp>")
    if(EXISTS "${PROJECT_SOURCE_DIR}/roms/md/Sonic The Hedgehog (USA, Europe).md")
        add_test(NAME megadrive_sonic_pc_native
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_megadrive_sonic_pc.py"
                    --recompiler "$<TARGET_FILE:m0recomp>"
                    --rom "${PROJECT_SOURCE_DIR}/roms/md/Sonic The Hedgehog (USA, Europe).md"
                    --replay "$<TARGET_FILE:md_audio_replay>")
    endif()
    # The YM2612 against ymfm (BSD-3, a test oracle only, never linked into a
    # generated project): clone https://github.com/aaronsgiles/ymfm there.
    set(YMFM_DIR "${PROJECT_SOURCE_DIR}/output/deps/ymfm" CACHE PATH "ymfm sources for the YM2612 comparison")
    if(EXISTS "${YMFM_DIR}/src/ymfm_opn.cpp")
        add_executable(md_ym_compare tests/md_ym_compare.cpp targets/megadrive/runtime/md_ym2612.c
            "${YMFM_DIR}/src/ymfm_opn.cpp" "${YMFM_DIR}/src/ymfm_adpcm.cpp"
            "${YMFM_DIR}/src/ymfm_ssg.cpp" "${YMFM_DIR}/src/ymfm_misc.cpp")
        target_include_directories(md_ym_compare PRIVATE "${YMFM_DIR}/src" targets/megadrive/runtime)
        target_link_libraries(md_ym_compare PRIVATE m)
        add_test(NAME megadrive_ym2612_matches_ymfm
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_md_ym_ymfm.py"
                    "$<TARGET_FILE:md_ym_compare>")
        if(EXISTS "${PROJECT_SOURCE_DIR}/roms/md/Sonic The Hedgehog (USA, Europe).md")
            set_property(TEST megadrive_sonic_pc_native APPEND PROPERTY ENVIRONMENT
                "MD_YM_COMPARE=$<TARGET_FILE:md_ym_compare>")
        endif()
    endif()
    add_executable(test_megadrive_pad tests/test_megadrive_pad.c targets/megadrive/runtime/md.c)
    target_include_directories(test_megadrive_pad PRIVATE targets/megadrive/runtime)
    add_test(NAME megadrive_pad_bus COMMAND test_megadrive_pad)
    add_executable(test_megadrive_full_bus tests/test_megadrive_full_bus.c
        targets/megadrive/runtime/md_full_bus.c targets/megadrive/runtime/md_full_audio.c
        targets/megadrive/runtime/md_full_video.c targets/megadrive/runtime/md_full_cpu.c
        targets/megadrive/runtime/md_ym2612.c)
    target_compile_definitions(test_megadrive_full_bus PRIVATE MD_ROM_EXTERNAL=1)
    target_include_directories(test_megadrive_full_bus PRIVATE targets/megadrive/runtime
        targets/m68k/runtime targets/common/runtime)
    target_link_libraries(test_megadrive_full_bus PRIVATE m0boy_z80_runtime m)
    add_test(NAME megadrive_full_bus COMMAND test_megadrive_full_bus)
    # the shared 68000 runtime on a machine that is not a Mega Drive
    add_executable(m68k_runtime_test tests/m68k_runtime_test.c)
    add_test(NAME m68k_runtime COMMAND m68k_runtime_test)
    # all 65536 opcodes: the illegal ones take their exception, the legal ones none of those
    # Independent reference: github.com/SingleStepTests/m68000, checked out outside the repository (skipped without).
    set(M68K_VECTORS_DIR "" CACHE PATH "v1 directory of the SingleStepTests 68000 vectors")
    add_executable(m68k_vectors_test tests/m68k_vectors_test.c)
    add_test(NAME m68k_vectors COMMAND m68k_vectors_test ${M68K_VECTORS_DIR})
    set_tests_properties(m68k_vectors PROPERTIES SKIP_RETURN_CODE 77)
    add_executable(m68k_illegal_test tests/m68k_illegal_test.c)
    add_test(NAME m68k_illegal COMMAND m68k_illegal_test)
    add_executable(m68k_calls_test tests/m68k_calls_test.cpp)
    target_include_directories(m68k_calls_test PRIVATE recompiler/src)
    target_link_libraries(m68k_calls_test PRIVATE m0recomp_core)
    add_test(NAME m68k_calls COMMAND m68k_calls_test)
    # every form of instruction, compiled against interpreted, on the machines that run from ROM; the generated C is
    # large and only its behaviour matters here: no optimisation, and a macro silently redefined is an error
    add_executable(m68k_forms_emit tests/m68k_forms_emit.cpp)
    target_include_directories(m68k_forms_emit PRIVATE recompiler/src)
    target_link_libraries(m68k_forms_emit PRIVATE m0recomp_core)
    add_custom_command(OUTPUT md_wake.c DEPENDS m68k_forms_emit COMMAND m68k_forms_emit md_wake.c)
    target_sources(test_megadrive_full_bus PRIVATE md_wake.c)
    # the audio journal (--ym-log) replayed without the machine: the same
    # chips and pipe (md_audio_core.h) on random schedules and real logs
    add_executable(md_audio_replay tests/md_audio_replay.c targets/megadrive/runtime/md_ym2612.c)
    target_include_directories(md_audio_replay PRIVATE targets/megadrive/runtime)
    add_executable(test_md_audio_replay tests/test_md_audio_replay.c
        targets/megadrive/runtime/md_full_bus.c targets/megadrive/runtime/md_full_audio.c
        targets/megadrive/runtime/md_full_video.c targets/megadrive/runtime/md_full_cpu.c
        targets/megadrive/runtime/md_ym2612.c md_wake.c)
    target_compile_definitions(test_md_audio_replay PRIVATE MD_ROM_EXTERNAL=1)
    target_include_directories(test_md_audio_replay PRIVATE targets/megadrive/runtime
        targets/m68k/runtime targets/common/runtime)
    target_link_libraries(test_md_audio_replay PRIVATE m0boy_z80_runtime m)
    add_test(NAME megadrive_audio_replay COMMAND test_md_audio_replay)
    # the chip's dated writes and computed status (md_chip.h) against the
    # per-sample core: random journals of writes, reads and renders
    add_executable(test_md_chip_state tests/test_md_chip_state.c
        targets/megadrive/runtime/md_ym2612.c)
    target_include_directories(test_md_chip_state PRIVATE targets/megadrive/runtime)
    add_test(NAME megadrive_md_chip_state COMMAND test_md_chip_state)
    # the AKA's second core (md_audio_thread.h): the split — machine posts,
    # consumer renders — against the single-core port path, statuses
    # included; the tight build wraps both rings
    add_executable(test_md_audio_thread tests/test_md_audio_thread.c
        targets/megadrive/runtime/md_ym2612.c)
    target_include_directories(test_md_audio_thread PRIVATE targets/megadrive/runtime)
    add_test(NAME megadrive_md_audio_thread COMMAND test_md_audio_thread)
    add_executable(test_md_audio_thread_tight tests/test_md_audio_thread.c
        targets/megadrive/runtime/md_ym2612.c)
    target_include_directories(test_md_audio_thread_tight PRIVATE targets/megadrive/runtime)
    target_compile_definitions(test_md_audio_thread_tight PRIVATE MD_AUDIO_RING=4)
    add_test(NAME megadrive_md_audio_thread_tight COMMAND test_md_audio_thread_tight)
    # the shared PSG library: the computed spans against the tick-by-tick
    # stepping, the three variants (Mega Drive, Game Gear, SG-1000 AN)
    add_executable(test_psg76489 tests/test_psg76489.c)
    target_include_directories(test_psg76489 PRIVATE targets/common/runtime)
    add_test(NAME psg76489_spans COMMAND test_psg76489)
    # the pipe's block pass (mix, resampler, DC removal) against the
    # per-sample emitter, NTSC and PAL
    add_executable(test_md_pipe_block tests/test_md_pipe_block.c)
    target_include_directories(test_md_pipe_block PRIVATE targets/megadrive/runtime
        targets/common/runtime)
    add_test(NAME megadrive_pipe_block COMMAND test_md_pipe_block)
    add_custom_command(OUTPUT ng_wake.c DEPENDS m68k_forms_emit COMMAND m68k_forms_emit --ng-wake ng_wake.c)
    add_executable(test_ng_wake tests/test_ng_wake.c ng_wake.c targets/neogeo/runtime/neogeo_m68k.c)
    target_compile_definitions(test_ng_wake PRIVATE NG_NATIVE=1 ng68k_irq_taken=ng_test_irq)
    target_link_libraries(test_ng_wake PRIVATE m0boy_neogeo_runtime)
    add_test(NAME ng_wake COMMAND test_ng_wake)
    add_custom_command(OUTPUT forms/md_forms.c forms/ng_forms.c forms/rom.bin forms/starts.txt
        DEPENDS m68k_forms_emit tests/m68k_forms.py
        COMMAND ${CMAKE_COMMAND} -E make_directory forms
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/m68k_forms.py forms/rom.bin forms/starts.txt
        COMMAND m68k_forms_emit forms/rom.bin forms/starts.txt forms)
    add_library(m68k_forms_md OBJECT tests/m68k_forms_test.c forms/md_forms.c)
    target_compile_definitions(m68k_forms_md PRIVATE MD_ROM_EXTERNAL=1)
    add_library(m68k_forms_ng OBJECT tests/m68k_forms_test.c forms/ng_forms.c)
    target_compile_definitions(m68k_forms_ng PRIVATE FORMS_NEOGEO=1)
    foreach(machine md ng)
        target_include_directories(m68k_forms_${machine} PRIVATE targets/m68k/runtime targets/megadrive/runtime
            targets/neogeo/runtime targets/sg1000/runtime targets/common/runtime)
        target_compile_options(m68k_forms_${machine} PRIVATE -O0 -g0 -Werror -fno-lto)
        add_executable(m68k_forms_${machine}_test $<TARGET_OBJECTS:m68k_forms_${machine}>)
        add_test(NAME m68k_forms_${machine} COMMAND m68k_forms_${machine}_test forms/rom.bin forms/starts.txt)
    endforeach()
    add_test(NAME neogeo_native_parity COMMAND m68k_forms_ng_test forms/rom.bin forms/starts.txt)
    add_dependencies(m68k_forms_ng m68k_forms_md)   # one writer for the two generated files
    add_executable(test_megadrive_vdp tests/test_megadrive_vdp.c targets/megadrive/runtime/md.c)
    target_include_directories(test_megadrive_vdp PRIVATE targets/megadrive/runtime)
    target_compile_definitions(test_megadrive_vdp PRIVATE MD_FULL_VDP=1)
    add_test(NAME megadrive_pc_vdp COMMAND test_megadrive_vdp)
    add_executable(test_register_ir tests/test_register_ir.cpp)
    target_link_libraries(test_register_ir PRIVATE m0recomp_core)
    add_test(NAME meta_register_ir_semantics COMMAND test_register_ir)
    add_test(NAME meta_register_ir_native
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_register_ir_native.py"
                --ir-test "$<TARGET_FILE:test_register_ir>" --runtime "${PROJECT_SOURCE_DIR}/targets/meta/runtime")
    set_tests_properties(meta_register_ir_native PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    add_test(NAME meta_register_ir_clang
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_register_ir_native.py"
                --ir-test "$<TARGET_FILE:test_register_ir>" --runtime "${PROJECT_SOURCE_DIR}/targets/meta/runtime"
                --compiler clang)
    set_tests_properties(meta_register_ir_clang PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    add_test(NAME meta_compiler_selection
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_arm_compiler.py")
    add_test(NAME meta_cmake_compiler_selection
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_cmake_compiler.py"
                --cmake "${CMAKE_COMMAND}" --selector "${PROJECT_SOURCE_DIR}/targets/meta/host/prefer_compiler.cmake")
    set(GBL_META_DIR "${PROJECT_SOURCE_DIR}/targets/meta")
set(GBL_CONSOLES_DIR "${CMAKE_CURRENT_SOURCE_DIR}/targets/consoles")
set(GBL_COMMON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/targets/common")
    file(GLOB GBL_META_RUNTIME_SOURCES "${GBL_META_DIR}/runtime/gbl_*.c")
    include_directories("${PROJECT_SOURCE_DIR}/targets/common/runtime") # m0_cache.h, shared with the Game Gear
    add_executable(test_meta_ppu_reference "${GBL_META_DIR}/tests/ppu_reference.c" ${GBL_META_RUNTIME_SOURCES})
    target_include_directories(test_meta_ppu_reference PRIVATE "${GBL_META_DIR}/runtime" "${GBL_META_DIR}/tests/config")
    add_test(NAME meta_ppu_matches_per_pixel_reference COMMAND test_meta_ppu_reference)
    add_executable(test_meta_ppu_reference_pal32 "${GBL_META_DIR}/tests/ppu_reference.c" ${GBL_META_RUNTIME_SOURCES})
    target_include_directories(test_meta_ppu_reference_pal32 PRIVATE "${GBL_META_DIR}/runtime" "${GBL_META_DIR}/tests/config")
    target_compile_definitions(test_meta_ppu_reference_pal32 PRIVATE GBL_PPU_PAL32=1 GBL_PPU_BATCH=1)
    add_test(NAME meta_ppu_pal32_matches_per_pixel_reference COMMAND test_meta_ppu_reference_pal32)

    # The CGB boot ROM's palettes: gbl_cgb_palettes.h against a run of the real
    # boot ROM (M0BOY_CGB_BOOT, never in the repository; skipped without it).
    # The same program with --sweep writes the tables.
    set(M0BOY_CGB_BOOT "${PROJECT_SOURCE_DIR}/roms/cgb/[BIOS] Nintendo Game Boy Color Boot ROM (World) (Rev 1).gbc"
        CACHE FILEPATH "Game Boy Color boot ROM for the palette test")
    add_executable(cgb_boot_palettes "${GBL_META_DIR}/tools/cgb_boot_palettes.c" ${GBL_META_RUNTIME_SOURCES})
    target_include_directories(cgb_boot_palettes PRIVATE "${GBL_META_DIR}/runtime" "${GBL_META_DIR}/tests/config_cgb_palettes")
    target_compile_definitions(cgb_boot_palettes PRIVATE GBL_CGB=1 M0_ROM_EXTERNAL)
    add_test(NAME cgb_boot_palettes COMMAND cgb_boot_palettes "${M0BOY_CGB_BOOT}" --check)
    set_tests_properties(cgb_boot_palettes PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME cgb_boot_hle COMMAND cgb_boot_palettes "${M0BOY_CGB_BOOT}" --hle)
    set_tests_properties(cgb_boot_hle PROPERTIES SKIP_RETURN_CODE 77)

    # every boot variant runs in the HLE or says why
    add_executable(test_meta_boot_variants "${GBL_META_DIR}/tests/boot_variants.c" ${GBL_META_RUNTIME_SOURCES})
    target_include_directories(test_meta_boot_variants PRIVATE "${GBL_META_DIR}/runtime" "${GBL_META_DIR}/tests/config_cgb_palettes")
    target_compile_definitions(test_meta_boot_variants PRIVATE GBL_CGB=1 M0_ROM_EXTERNAL)
    add_test(NAME meta_boot_variants COMMAND test_meta_boot_variants)

    # Super Game Boy command reception
    add_executable(test_meta_sgb "${GBL_META_DIR}/tests/sgb_packets.c" "${GBL_META_DIR}/runtime/gbl_sgb.c")
    target_include_directories(test_meta_sgb PRIVATE "${GBL_META_DIR}/runtime")
    add_test(NAME meta_sgb_packets COMMAND test_meta_sgb)
    add_executable(test_meta_sgb_core "${GBL_META_DIR}/tests/sgb_core.c" ${GBL_META_RUNTIME_SOURCES})
    target_include_directories(test_meta_sgb_core PRIVATE "${GBL_META_DIR}/runtime" "${GBL_META_DIR}/tests/config_cgb_cart")
    target_compile_definitions(test_meta_sgb_core PRIVATE GBL_SGB=1)
    add_test(NAME meta_sgb_core COMMAND test_meta_sgb_core)

    # boot state, cartridge RAM beside the MBC3 clock, serial port
    add_executable(test_meta_hw_rules "${GBL_META_DIR}/tests/hw_rules.c" ${GBL_META_RUNTIME_SOURCES})
    target_include_directories(test_meta_hw_rules PRIVATE "${GBL_META_DIR}/runtime" "${GBL_META_DIR}/tests/config_cgb_cart")
    target_compile_definitions(test_meta_hw_rules PRIVATE GBL_CGB=1)
    add_test(NAME meta_hardware_rules COMMAND test_meta_hw_rules)
    add_executable(test_meta_hw_rules_rom_ram "${GBL_META_DIR}/tests/hw_rules.c" ${GBL_META_RUNTIME_SOURCES})
    target_include_directories(test_meta_hw_rules_rom_ram PRIVATE "${GBL_META_DIR}/runtime" "${GBL_META_DIR}/tests/config_rom_ram")
    add_test(NAME meta_hardware_rules_rom_ram COMMAND test_meta_hw_rules_rom_ram)
    add_executable(test_meta_hw_rules_huc1 "${GBL_META_DIR}/tests/hw_rules.c" ${GBL_META_RUNTIME_SOURCES})
    target_include_directories(test_meta_hw_rules_huc1 PRIVATE "${GBL_META_DIR}/runtime" "${GBL_META_DIR}/tests/config_huc1")
    add_test(NAME meta_hardware_rules_huc1 COMMAND test_meta_hw_rules_huc1)

    add_executable(test_meta_lcd_queue "${GBL_META_DIR}/tests/lcd_queue.c")
    target_include_directories(test_meta_lcd_queue PRIVATE "${GBL_CONSOLES_DIR}/meta")
    add_test(NAME meta_lcd_queue_is_fifo_and_lossless COMMAND test_meta_lcd_queue)

    add_executable(test_meta_display_sim "${GBL_META_DIR}/tests/display_sim.c"
        "${GBL_META_DIR}/platform/gbl_display.c" "${GBL_META_DIR}/platform/gbl_palettes.c"
        ${GBL_META_RUNTIME_SOURCES})
    target_include_directories(test_meta_display_sim PRIVATE "${GBL_META_DIR}/runtime"
        "${GBL_META_DIR}/tests/config" "${GBL_META_DIR}/platform" "${GBL_COMMON_DIR}/platform" "${GBL_CONSOLES_DIR}/meta" "${GBL_META_DIR}/tests")
    add_test(NAME gbl_display_panel_matches_reference COMMAND test_meta_display_sim)

    add_executable(test_meta_display_sim_stream "${GBL_META_DIR}/tests/display_sim.c"
        "${GBL_META_DIR}/platform/gbl_display.c" "${GBL_META_DIR}/platform/gbl_palettes.c"
        ${GBL_META_RUNTIME_SOURCES})
    target_include_directories(test_meta_display_sim_stream PRIVATE "${GBL_META_DIR}/runtime"
        "${GBL_META_DIR}/tests/config" "${GBL_META_DIR}/platform" "${GBL_COMMON_DIR}/platform" "${GBL_CONSOLES_DIR}/meta" "${GBL_META_DIR}/tests")
    target_compile_definitions(test_meta_display_sim_stream PRIVATE META_MERGE_MODES=0)
    add_test(NAME gbl_display_stream_profile_matches_reference COMMAND test_meta_display_sim_stream)

    # 12-bit panel (META_LCD_12BPP): rows packed in place, read back as the panel would.
    add_executable(test_meta_display_sim_12bpp "${GBL_META_DIR}/tests/display_sim.c"
        "${GBL_META_DIR}/platform/gbl_display.c" "${GBL_META_DIR}/platform/gbl_palettes.c"
        ${GBL_META_RUNTIME_SOURCES})
    target_include_directories(test_meta_display_sim_12bpp PRIVATE "${GBL_META_DIR}/runtime"
        "${GBL_META_DIR}/tests/config" "${GBL_META_DIR}/platform" "${GBL_COMMON_DIR}/platform" "${GBL_CONSOLES_DIR}/meta"
        "${GBL_META_DIR}/tests")
    target_compile_definitions(test_meta_display_sim_12bpp PRIVATE META_LCD_12BPP=1)
    add_test(NAME meta_display_12bpp_matches_reference COMMAND test_meta_display_sim_12bpp)

    # Exercise both compact data structures and the original layout, including
    # short DMA strips, TBLEND fallback, TBLEND with one held line (with and
    # without the merge modes' table) and the 12-bit panel path.
    foreach(variant legacy merge_tblend2 short short_tile short_tblend2 short_12bpp)
        set(test_name test_meta_display_${variant})
        add_executable(${test_name} "${GBL_META_DIR}/tests/display_sim.c"
            "${GBL_META_DIR}/platform/gbl_display.c"
            "${GBL_META_DIR}/platform/gbl_palettes.c" ${GBL_META_RUNTIME_SOURCES})
        target_include_directories(${test_name} PRIVATE "${GBL_META_DIR}/runtime"
            "${GBL_META_DIR}/tests/config" "${GBL_META_DIR}/platform" "${GBL_COMMON_DIR}/platform"
            "${GBL_CONSOLES_DIR}/meta" "${GBL_META_DIR}/tests")
        if(variant STREQUAL "legacy")
            target_compile_definitions(${test_name} PRIVATE META_DISPLAY_COMPACT=0 META_STRIP_LINES=4)
        elseif(variant STREQUAL "merge_tblend2")
            target_compile_definitions(${test_name} PRIVATE META_TBLEND=2)
        else()
            target_compile_definitions(${test_name} PRIVATE META_DISPLAY_COMPACT=1
                META_STRIP_LINES=2 META_LCD_BUFFERS=2 META_MERGE_MODES=0)
            if(variant STREQUAL "short_tile")
                target_compile_definitions(${test_name} PRIVATE META_TBLEND=0)
            elseif(variant STREQUAL "short_tblend2")
                target_compile_definitions(${test_name} PRIVATE META_TBLEND=2)
            elseif(variant STREQUAL "short_12bpp")
                target_compile_definitions(${test_name} PRIVATE META_LCD_12BPP=1)
            endif()
        endif()
        add_test(NAME meta_display_${variant}_matches_reference COMMAND ${test_name})
    endforeach()

    add_executable(test_meta_menu_slices "${GBL_META_DIR}/tests/menu_slices.cpp"
        "${GBL_COMMON_DIR}/platform/m0_menu.cpp")
    target_include_directories(test_meta_menu_slices PRIVATE "${GBL_META_DIR}/tests/stubs"
        "${GBL_META_DIR}/tests/config" "${GBL_META_DIR}/runtime" "${GBL_META_DIR}/platform" "${GBL_COMMON_DIR}/platform")
    target_compile_options(test_meta_menu_slices PRIVATE -UNDEBUG)
    add_test(NAME meta_menu_short_scratch_matches_full_band COMMAND test_meta_menu_slices)

    # m0_cache.inc against a card that refuses writes, and a menu lending the whole pool.
    add_executable(test_m0_cache_failures tests/test_m0_cache_failures.c)
    target_include_directories(test_m0_cache_failures PRIVATE targets/common/runtime)
    target_compile_options(test_m0_cache_failures PRIVATE -UNDEBUG -fsanitize=address,undefined)
    target_link_options(test_m0_cache_failures PRIVATE -fsanitize=address,undefined)
    add_test(NAME m0_cache_refused_write_back_and_full_lend COMMAND test_m0_cache_failures)

    # Cartridge RAM cache on the card: 8 KiB, and 32 KiB in four MBC5 banks.
    foreach(variant 1 2 8 8_32k 8_32k_dbg 8_stk)
        string(REGEX REPLACE "_.*" "" ways ${variant})
        add_executable(test_meta_cache_${variant} "${GBL_META_DIR}/tests/cache_lru.c" ${GBL_META_RUNTIME_SOURCES})
        target_include_directories(test_meta_cache_${variant} PRIVATE "${GBL_META_DIR}/tests/config_stream"
            "${GBL_META_DIR}/runtime")
        target_compile_definitions(test_meta_cache_${variant} PRIVATE GBL_ERAM_CACHE_SECTORS=${ways} GBL_CACHE_UNIFIED=0)
        if(variant MATCHES "_32k")
            target_compile_definitions(test_meta_cache_${variant} PRIVATE GBL_ERAM_SIZE=32768)
        endif()
        if(variant MATCHES "_dbg")
            target_compile_definitions(test_meta_cache_${variant} PRIVATE GBL_DEBUG_ERAM_MAPS=1 GBL_DEBUG_ERAM_SUM=1)
        endif()
        if(variant MATCHES "_stk")
            target_compile_definitions(test_meta_cache_${variant} PRIVATE GBL_DEBUG_STACK=1)
        endif()
        target_compile_options(test_meta_cache_${variant} PRIVATE -UNDEBUG)
        add_test(NAME meta_cache_lru_${variant}_ways_and_resident_bank0 COMMAND test_meta_cache_${variant})
    endforeach()

    # One pool for the streamed ROM and the cartridge RAM, per block size.
    foreach(block 16 32 64 128 256 512)
        add_executable(test_meta_cache_unified_${block} "${GBL_META_DIR}/tests/cache_unified.c" ${GBL_META_RUNTIME_SOURCES})
        target_include_directories(test_meta_cache_unified_${block} PRIVATE "${GBL_META_DIR}/tests/config_stream"
            "${GBL_META_DIR}/runtime")
        target_compile_definitions(test_meta_cache_unified_${block} PRIVATE GBL_CACHE_UNIFIED=1
            GBL_CACHE_BLOCK=${block} GBL_CACHE_BYTES=3072 GBL_CACHE_MENU_STACK=1024)
        target_compile_options(test_meta_cache_unified_${block} PRIVATE -UNDEBUG)
        add_test(NAME meta_cache_unified_${block}_rom_and_ram_one_pool COMMAND test_meta_cache_unified_${block})
    endforeach()

    # The cache's blocks after its fixed part (GBL_CACHE_DYN) coming and
    # going: the unified pool, and the ROM sectors beside the RAM's cache.
    foreach(variant unified_64 unified_128 unified_512 stream)
        add_executable(test_meta_cache_dyn_${variant} "${GBL_META_DIR}/tests/cache_unified.c" ${GBL_META_RUNTIME_SOURCES})
        target_include_directories(test_meta_cache_dyn_${variant} PRIVATE "${GBL_META_DIR}/tests/config_stream"
            "${GBL_META_DIR}/runtime")
        target_compile_definitions(test_meta_cache_dyn_${variant} PRIVATE GBL_CACHE_DYN=1 GBL_CACHE_DYN_INLINE=1)
        if(variant MATCHES "unified_")
            string(REPLACE "unified_" "" block ${variant})
            target_compile_definitions(test_meta_cache_dyn_${variant} PRIVATE GBL_CACHE_UNIFIED=1
                GBL_CACHE_BLOCK=${block} GBL_CACHE_BYTES=3072 GBL_CACHE_MENU_STACK=1024)
        else()
            target_compile_definitions(test_meta_cache_dyn_${variant} PRIVATE GBL_CACHE_UNIFIED=0
                GBL_STREAM_SECTORS=4 GBL_ERAM_CACHE_SECTORS=2)
        endif()
        target_compile_options(test_meta_cache_dyn_${variant} PRIVATE -UNDEBUG)
        add_test(NAME meta_cache_dyn_${variant}_blocks_come_and_go COMMAND test_meta_cache_dyn_${variant})
    endforeach()

    # The stack pool's policy over a simulated RAM (m0_stack_pool.h).
    add_executable(test_m0_stack_pool "${GBL_META_DIR}/tests/stack_pool.c")
    target_compile_options(test_m0_stack_pool PRIVATE -UNDEBUG)
    add_test(NAME m0_stack_pool_stack_first COMMAND test_m0_stack_pool)

    add_executable(test_meta_lcd_pack "${GBL_META_DIR}/tests/lcd_pack.c")
    target_include_directories(test_meta_lcd_pack PRIVATE "${GBL_CONSOLES_DIR}/meta")
    add_test(NAME meta_lcd_pack444_matches_st7735 COMMAND test_meta_lcd_pack)

    add_executable(test_meta_apu_lfsr "${GBL_META_DIR}/tests/apu_lfsr.c")
    target_include_directories(test_meta_apu_lfsr PRIVATE "${GBL_META_DIR}/runtime")
    add_test(NAME meta_apu_lfsr_matches_per_clock COMMAND test_meta_apu_lfsr)

    add_test(NAME meta_target_end_to_end
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_meta_target_e2e.py"
                --m0recomp "$<TARGET_FILE:m0recomp>")
    set_tests_properties(meta_target_end_to_end PROPERTIES TIMEOUT 600)

    # MBC3 RTC: register semantics, machine-time advance and .SAV persistence.
    add_test(NAME meta_rtc_e2e
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_meta_rtc_e2e.py"
                --m0recomp "$<TARGET_FILE:m0recomp>")
    set_tests_properties(meta_rtc_e2e PROPERTIES TIMEOUT 600)

    # CGB mode: palettes, VRAM banks, GDMA, attributes, double speed; the
    # precise/fast builds print the interpreter's run_hash in colour mode.
    add_test(NAME meta_cgb_e2e
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_meta_cgb_e2e.py"
                --m0recomp "$<TARGET_FILE:m0recomp>")
    set_tests_properties(meta_cgb_e2e PROPERTIES TIMEOUT 600)

    # --rtcode takes each line's pc as the only head (no byte walk in m0recomp)
    add_test(NAME gb_rtcode_heads
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_gb_rtcode.py"
                --m0recomp "$<TARGET_FILE:m0recomp>")
    set_tests_properties(gb_rtcode_heads PROPERTIES TIMEOUT 300)

    add_test(NAME meta_random
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_meta_random.py"
                --m0recomp "$<TARGET_FILE:m0recomp>")
    set_tests_properties(meta_random PROPERTIES TIMEOUT 900)

    add_test(NAME meta_stat_e2e
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_meta_stat_e2e.py"
                --m0recomp "$<TARGET_FILE:m0recomp>")
    set_tests_properties(meta_stat_e2e PROPERTIES TIMEOUT 600)

    # ESPboy: raw/partly packed flash images, precise runtime parity, no SD.
    add_test(NAME meta_espboy_target
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_espboy_target.py"
                --m0recomp "$<TARGET_FILE:m0recomp>")
    set_tests_properties(meta_espboy_target PROPERTIES TIMEOUT 300)

    # PC (SDL2): the firmware is built and run head first on the CI machine;
    # the build is skipped when SDL2 is missing.
    add_test(NAME meta_pc_target
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_pc_target.py"
                "$<TARGET_FILE:m0recomp>")
    set_tests_properties(meta_pc_target PROPERTIES TIMEOUT 1200)

    # ODROID-GO and Gamebuino AKA: project ownership and host parity; the
    # real ESP32 build runs when ODROID_PIO / AKA_PIO points at pio.
    add_test(NAME meta_odroid_target
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_odroid_target.py"
                "$<TARGET_FILE:m0recomp>")
    set_tests_properties(meta_odroid_target PROPERTIES TIMEOUT 600)
    add_test(NAME meta_aka_target
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_aka_target.py"
                "$<TARGET_FILE:m0recomp>")
    set_tests_properties(meta_aka_target PROPERTIES TIMEOUT 600)
    add_test(NAME sega_aka_target
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_sega_aka_target.py"
                "$<TARGET_FILE:m0recomp>")
    set_tests_properties(sega_aka_target PROPERTIES TIMEOUT 600)

    # Pokitto firmware also links when arm-none-eabi-gcc exists.
    add_test(NAME meta_pokitto_target
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_pokitto_target.py"
                --m0recomp "$<TARGET_FILE:m0recomp>")
    set_tests_properties(meta_pokitto_target PROPERTIES TIMEOUT 300)

    add_executable(test_meta_fat_check "${GBL_META_DIR}/tests/fat_check.c"
        "${GBL_COMMON_DIR}/platform/m0_fat.c")
    target_include_directories(test_meta_fat_check PRIVATE "${GBL_META_DIR}/platform" "${GBL_COMMON_DIR}/platform")
    add_test(NAME m0_fat_finds_streamed_rom
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_meta_fat.py"
                --fat-check "$<TARGET_FILE:test_meta_fat_check>")
endif()
