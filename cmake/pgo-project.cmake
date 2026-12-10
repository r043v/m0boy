# Profile-guided build with link-time optimisation of any project m0recomp generated (cmake -P,
# gcc): instrumented build, one training run of the game, optimised build.
#   cmake -DSRC=<project dir with CMakeLists.txt, e.g. <out>/host> -DOUT=<dir>
#         -DTRAIN="<executable>;<argument>;..." [-DJOBS=<n>] -P cmake/pgo-project.cmake
# TRAIN names an executable of the build and its arguments, e.g. "rom_host;--frames;1800".
# OUT/obj then holds the optimised binaries.  The training run must exit with status 0.
foreach(v SRC OUT TRAIN)
  if(NOT ${v})
    message(FATAL_ERROR "pgo-project: -D${v}=... is required")
  endif()
endforeach()
if(NOT JOBS)
  set(JOBS 4)
endif()
get_filename_component(SRC "${SRC}" ABSOLUTE)
get_filename_component(OUT "${OUT}" ABSOLUTE)
set(PROF "${OUT}/profile")
set(B "${OUT}/obj")   # the same path for both stages: the profile files are named after the objects
find_program(GCC_AR gcc-ar REQUIRED)
find_program(GCC_RANLIB gcc-ranlib REQUIRED)
file(REMOVE_RECURSE "${PROF}" "${B}")
file(MAKE_DIRECTORY "${PROF}")
file(WRITE "${OUT}/gen.rsp" "-flto=auto -fprofile-generate=${PROF}\n")
file(WRITE "${OUT}/use.rsp" "-flto=auto -fprofile-use=${PROF} -fprofile-partial-training -Wno-missing-profile\n")

function(run)
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE r OUTPUT_QUIET ERROR_VARIABLE e)
  if(NOT r EQUAL 0)
    message(FATAL_ERROR "pgo-project: ${ARGN}\n${e}")
  endif()
endfunction()
function(build stage)
  run(${CMAKE_COMMAND} -S "${SRC}" -B "${B}" -G Ninja -DCMAKE_BUILD_TYPE=Release
      -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++
      "-DCMAKE_C_FLAGS=@${OUT}/${stage}.rsp" "-DCMAKE_CXX_FLAGS=@${OUT}/${stage}.rsp"
      "-DCMAKE_EXE_LINKER_FLAGS=@${OUT}/${stage}.rsp"
      "-DCMAKE_AR=${GCC_AR}" "-DCMAKE_RANLIB=${GCC_RANLIB}")
  run(${CMAKE_COMMAND} --build "${B}" -j${JOBS})
endfunction()

message(STATUS "pgo-project: instrumented build")
build(gen)
message(STATUS "pgo-project: training run")
list(POP_FRONT TRAIN exe)
run("${B}/${exe}" ${TRAIN})
message(STATUS "pgo-project: optimised build")
build(use)
message(STATUS "pgo-project: ${B}/${exe}")
