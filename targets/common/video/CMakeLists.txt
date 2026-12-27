# The Vulkan video backend shared by the consoles (m0_vk.h).  Without the Vulkan SDK the target is simply not
# defined and the software renderer is used.
find_package(Vulkan QUIET)
find_program(M0_GLSLANG glslangValidator)
if(NOT Vulkan_FOUND OR NOT M0_GLSLANG)
  return()
endif()
# m0_spirv(<list of headers> <source> <name>): <name>.h holding the array <name>
function(m0_spirv out source name)
  set(header "${CMAKE_CURRENT_BINARY_DIR}/${name}.h")
  add_custom_command(OUTPUT "${header}"
    COMMAND "${M0_GLSLANG}" -V --target-env vulkan1.0 --vn ${name} -o "${header}" "${source}"
    DEPENDS "${source}" VERBATIM)
  set(${out} ${${out}} "${header}" PARENT_SCOPE)
endfunction()
set(_headers "")
m0_spirv(_headers "${CMAKE_CURRENT_SOURCE_DIR}/shaders/m0_present.vert" m0_present_vert_spirv)
m0_spirv(_headers "${CMAKE_CURRENT_SOURCE_DIR}/shaders/m0_present.frag" m0_present_frag_spirv)
add_library(m0boy_vk STATIC m0_vk.c m0_vk_swapchain.c m0_vcapture.c ${_headers})
target_include_directories(m0boy_vk PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(m0boy_vk PUBLIC Vulkan::Vulkan)

# each console's compositor shader
set(_headers "")
m0_spirv(_headers "${PROJECT_SOURCE_DIR}/targets/wonderswan/video/ws.comp" ws_comp_spirv)
add_custom_target(m0boy_ws_shaders DEPENDS ${_headers})
set(_headers "")
m0_spirv(_headers "${PROJECT_SOURCE_DIR}/targets/sg1000/video/tms9918.comp" sg_tms_spirv)
add_custom_target(m0boy_sg_shaders DEPENDS ${_headers})
set(_headers "")
m0_spirv(_headers "${PROJECT_SOURCE_DIR}/targets/gamegear/video/sega_vdp.comp" sega_vdp_spirv)
add_custom_target(m0boy_gg_shaders DEPENDS ${_headers})
set(_headers "")
m0_spirv(_headers "${PROJECT_SOURCE_DIR}/targets/meta/video/gb_ppu.comp" gb_ppu_spirv)
add_custom_target(m0boy_gb_shaders DEPENDS ${_headers})
set(_headers "")
m0_spirv(_headers "${PROJECT_SOURCE_DIR}/targets/nes/video/nes_ppu.comp" nes_ppu_spirv)
add_custom_target(m0boy_nes_shaders DEPENDS ${_headers})
