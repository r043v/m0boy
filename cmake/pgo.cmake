# Profile-guided build with link-time optimisation of the m0boy host tree (cmake -P, gcc):
# instrumented build, training on the CTest suite, optimised build.
#   cmake -DOUT=<dir> [-DJOBS=<n>] [-DINCLUDE=<ctest -R regex>] [-DEXCLUDE=<ctest -E regex>]
#         [-DTIMEOUT=<per-test seconds>] [-DCONFIGURE=<extra cmake arguments, ;-separated>] -P cmake/pgo.cmake
# OUT (default build-pgo) then holds the optimised binaries in obj/bin.  The training runs the
# repository's own CTest suite (the end-to-end tests drive m0recomp and every runtime): the
# firmware-building targets (arm-none-eabi, PlatformIO) are excluded by default — they do not
# exercise the host binaries and need external toolchains (override with -DEXCLUDE).
# GCC is required (gcc-ar/gcc-ranlib for the LTO archives; M0BOY_PREFER_CLANG=OFF is passed to
# the build so the recompiler's C++ compiles under g++ too).
if(NOT OUT)
  set(OUT "${CMAKE_CURRENT_LIST_DIR}/../build-pgo")
endif()
if(NOT JOBS)
  set(JOBS 4)
endif()
if(NOT EXCLUDE)
  set(EXCLUDE "_target$")   # meta/sega firmware builds: not host work, external toolchains
endif()
if(NOT TIMEOUT)
  set(TIMEOUT 600)
endif()
get_filename_component(SRC "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
get_filename_component(OUT "${OUT}" ABSOLUTE)
set(PROF "${OUT}/profile")
set(B "${OUT}/obj")   # the same path for both stages: the profile files are named after the objects
find_program(GCC_AR gcc-ar REQUIRED)
find_program(GCC_RANLIB gcc-ranlib REQUIRED)
file(REMOVE_RECURSE "${PROF}" "${OUT}/train")
file(MAKE_DIRECTORY "${PROF}")
file(TO_CMAKE_PATH "${PROF}" PROF)   # forward slashes: the -fprofile-* paths end up in the objects

# the same flags for C and C++ (m0recomp is C++): one response file per stage
file(WRITE "${OUT}/gen.rsp" "-flto=auto -fprofile-update=atomic -fprofile-generate=${PROF}\n")
file(WRITE "${OUT}/use.rsp" "-flto=auto -fprofile-use=${PROF} -fprofile-partial-training -Wno-missing-profile\n")

function(run)
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE r OUTPUT_QUIET ERROR_VARIABLE e)
  if(NOT r EQUAL 0)
    message(FATAL_ERROR "pgo: ${ARGN}\n${e}")
  endif()
endfunction()
function(build)
  run(${CMAKE_COMMAND} -S "${SRC}" -B "${B}" -G Ninja
      "-DCMAKE_C_COMPILER=gcc" "-DCMAKE_CXX_COMPILER=g++" "-DM0BOY_PREFER_CLANG=OFF"
      "-DCMAKE_C_FLAGS=@${OUT}/${stage}.rsp" "-DCMAKE_CXX_FLAGS=@${OUT}/${stage}.rsp"
      "-DCMAKE_EXE_LINKER_FLAGS=@${OUT}/${stage}.rsp" "-DCMAKE_SHARED_LINKER_FLAGS=@${OUT}/${stage}.rsp"
      "-DCMAKE_AR=${GCC_AR}" "-DCMAKE_RANLIB=${GCC_RANLIB}"
      -DBUILD_TESTS=ON ${CONFIGURE})
  run(${CMAKE_COMMAND} --build "${B}" -j${JOBS})
endfunction()

set(stage gen)
message(STATUS "pgo: instrumented build")
build()
message(STATUS "pgo: training (CTest suite)")
set(ctest_args --test-dir "${B}" -j${JOBS} --timeout ${TIMEOUT} --output-on-failure)
if(INCLUDE)
  list(APPEND ctest_args -R "${INCLUDE}")
endif()
if(EXCLUDE)
  list(APPEND ctest_args -E "${EXCLUDE}")
endif()
execute_process(COMMAND ${CMAKE_CTEST_COMMAND} ${ctest_args}
  RESULT_VARIABLE r OUTPUT_VARIABLE out ERROR_VARIABLE e)
if(NOT r EQUAL 0)
  # known-failing tests (pre-existing to this script) must not block training:
  # the profiles they did write are still merged by the runtime below
  message(WARNING "pgo: the CTest training run reported failures:\n${out}${e}")
endif()
set(stage use)
message(STATUS "pgo: optimised build")
build()
message(STATUS "pgo: ${B}/bin (m0recomp, hosts, players)")
