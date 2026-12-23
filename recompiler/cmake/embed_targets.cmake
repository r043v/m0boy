# cmake -DROOT=<checkout> -DOUT=<file.cpp> -P embed_targets.cmake
# Packs targets/ (the runtimes and templates every generated project is made
# of) into a C++ array, so a program linked with libm0recomp needs no checkout.
file(GLOB_RECURSE files RELATIVE "${ROOT}" "${ROOT}/targets/*")
list(FILTER files EXCLUDE REGEX "__pycache__")
list(APPEND files "recompiler/src/cpu/armv4t/emitter.h" "recompiler/src/cpu/armv4t/regions.h"
    "recompiler/src/system/gp32_aot.cpp"
    "recompiler/src/system/gp32_aot_templates.inc"
    "recompiler/include/m0boy/gp32_aot.h")
list(SORT files)
set(list "${OUT}.files")
list(JOIN files "\n" names)
file(WRITE "${list}" "${names}\n")
execute_process(COMMAND ${CMAKE_COMMAND} -E tar czf "${OUT}.tar.gz" --files-from=${list}
  WORKING_DIRECTORY "${ROOT}" RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "cannot pack targets/")
endif()
# the key of the extracted copy: the contents, not the archive's timestamps
set(hashes "")
foreach(file IN LISTS files)
  file(SHA256 "${ROOT}/${file}" hash)
  string(APPEND hashes "${file} ${hash}\n")
endforeach()
string(SHA256 key "${hashes}")
string(SUBSTRING ${key} 0 16 key)
file(READ "${OUT}.tar.gz" bytes HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${bytes}")
file(WRITE "${OUT}" "extern const char M0BOY_TARGETS_KEY[] = \"${key}\";
extern const unsigned char M0BOY_TARGETS[] = {${bytes}};
extern const unsigned long M0BOY_TARGETS_SIZE = sizeof M0BOY_TARGETS;
")
