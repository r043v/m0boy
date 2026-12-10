# One-command profile-guided build (cmake -P) of a project m0recomp generated, where this file
# travels as m0boy_pgo.cmake, or of any tree that includes cmake/optimise.cmake: instrumented
# build, training run, optimised build.  gcc or clang.
#   cmake -DTRAIN="rom_host;--frames;1800" -P <project>/m0boy_pgo.cmake
#
#   TRAIN      an executable of the build and its arguments.  A generated host carries its ROM,
#              so it needs nothing but a frame count.  The run must exit with status 0.
#   SRC        the project (default: the directory of this file)
#   OUT        the build directory (default: <SRC>/build-pgo); the binaries end up there
#   TARGET     build this target only
#   CONFIGURE  extra cmake arguments, ;-separated
#   JOBS       parallel compilations (default 4: big generated projects need memory)
if(NOT TRAIN)
  message(FATAL_ERROR "pgo: -DTRAIN=\"<executable>;<argument>;...\" is required")
endif()
if(NOT SRC)
  set(SRC "${CMAKE_CURRENT_LIST_DIR}")
endif()
get_filename_component(SRC "${SRC}" ABSOLUTE)
if(NOT EXISTS "${SRC}/CMakeLists.txt")
  message(FATAL_ERROR "pgo: no CMakeLists.txt in ${SRC} (-DSRC=<project>)")
endif()
if(NOT OUT)
  set(OUT "${SRC}/build-pgo")
endif()
get_filename_component(OUT "${OUT}" ABSOLUTE)
if(NOT JOBS)
  set(JOBS 4)
endif()
set(only "")
if(TARGET)
  set(only --target ${TARGET})
endif()

function(run)
  execute_process(COMMAND ${ARGN} WORKING_DIRECTORY "${OUT}" RESULT_VARIABLE r OUTPUT_QUIET ERROR_VARIABLE e)
  if(NOT r EQUAL 0)
    message(FATAL_ERROR "pgo: ${ARGN}\n${e}")
  endif()
endfunction()
function(build stage)
  run(${CMAKE_COMMAND} -S "${SRC}" -B "${OUT}" -DCMAKE_BUILD_TYPE=Release -DM0BOY_PGO=${stage} ${CONFIGURE})
  run(${CMAKE_COMMAND} --build "${OUT}" --clean-first -j ${JOBS} ${only})
endfunction()

file(MAKE_DIRECTORY "${OUT}")
file(REMOVE_RECURSE "${OUT}/pgo")   # a profile of older sources would only mislead
message(STATUS "pgo: instrumented build")
build(generate)
message(STATUS "pgo: training run")
set(train ${TRAIN})
list(POP_FRONT train exe)
find_program(PGO_EXE NAMES ${exe} PATHS "${OUT}" "${OUT}/bin" NO_DEFAULT_PATH NO_CACHE)
if(NOT PGO_EXE)
  message(FATAL_ERROR "pgo: no executable ${exe} in ${OUT}")
endif()
run("${PGO_EXE}" ${train})
message(STATUS "pgo: optimised build")
build(use)
message(STATUS "pgo: ${PGO_EXE}")
