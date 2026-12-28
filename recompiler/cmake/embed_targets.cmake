# cmake -DROOT=<checkout> -DOUT=<file.cpp> -P embed_targets.cmake
# Packs targets/ (the runtimes and templates every generated project is made
# of) into a C++ array, so a program linked with libm0recomp needs no checkout.
file(GLOB_RECURSE files RELATIVE "${ROOT}" "${ROOT}/targets/*")
list(FILTER files EXCLUDE REGEX "__pycache__")
include("${CMAKE_CURRENT_LIST_DIR}/gp32_sources.cmake")
# A source a listed one includes must be listed too, or the written project
# does not build.
foreach(source IN LISTS M0BOY_GP32_SOURCES)
  get_filename_component(dir "${ROOT}/${source}" DIRECTORY)
  file(STRINGS "${ROOT}/${source}" includes REGEX "^[ \t]*#[ \t]*include[ \t]+\"")
  foreach(line IN LISTS includes)
    string(REGEX REPLACE "^[^\"]*\"([^\"]+)\".*$" "\\1" name "${line}")
    foreach(base "${dir}" "${ROOT}/recompiler/include")
      get_filename_component(path "${base}/${name}" ABSOLUTE)
      if(EXISTS "${path}")
        file(RELATIVE_PATH path "${ROOT}" "${path}")
        if(NOT path MATCHES "^targets/" AND NOT path IN_LIST M0BOY_GP32_SOURCES)
          message(FATAL_ERROR "${source} includes ${path}: add it to recompiler/cmake/gp32_sources.cmake")
        endif()
        break()
      endif()
    endforeach()
  endforeach()
endforeach()
list(APPEND files ${M0BOY_GP32_SOURCES})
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
