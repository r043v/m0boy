# Profile-guided optimisation as a configure option of the host tree, gcc or clang, trained on the run of
# your choice (cmake/pgo.cmake is the one-command gcc build trained on the CTest suite).
#   cmake -B build -DM0BOY_PGO=generate . && cmake --build build
#   build/bin/<host> <rom> --frames 3000          (play what matters: this is the training run)
#   cmake -B build -DM0BOY_PGO=use . && cmake --build build --clean-first
# Both stages must share the build directory (gcc names the profiles after the objects).
# Code the training run never reached is still optimised normally.
set(M0BOY_PGO "off" CACHE STRING "Profile-guided optimisation of the host tree: off, generate or use")
set_property(CACHE M0BOY_PGO PROPERTY STRINGS off generate use)
set(M0BOY_PGO_DIR "${CMAKE_BINARY_DIR}/pgo" CACHE PATH "Profile directory for M0BOY_PGO")

if(M0BOY_PGO STREQUAL "off")
  return()
endif()
if(NOT CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  message(FATAL_ERROR "M0BOY_PGO needs gcc or clang")
endif()

if(M0BOY_PGO STREQUAL "generate")
  file(MAKE_DIRECTORY "${M0BOY_PGO_DIR}")
  set(_pgo -fprofile-generate=${M0BOY_PGO_DIR})
  if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    list(APPEND _pgo -fprofile-update=prefer-atomic)
  endif()
  add_compile_options(${_pgo})
  add_link_options(${_pgo})
elseif(M0BOY_PGO STREQUAL "use")
  if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    set(_pgo -fprofile-use=${M0BOY_PGO_DIR} -fprofile-partial-training -fprofile-correction
             -Wno-missing-profile -Wno-coverage-mismatch)
  else()
    file(GLOB _raw "${M0BOY_PGO_DIR}/*.profraw")
    set(_data "${M0BOY_PGO_DIR}/merged.profdata")
    if(_raw)
      find_program(LLVM_PROFDATA llvm-profdata REQUIRED)
      execute_process(COMMAND "${LLVM_PROFDATA}" merge -o "${_data}" ${_raw} RESULT_VARIABLE _r)
      if(NOT _r EQUAL 0)
        message(FATAL_ERROR "M0BOY_PGO: llvm-profdata merge failed")
      endif()
    endif()
    if(NOT EXISTS "${_data}")
      message(FATAL_ERROR "M0BOY_PGO=use: no profile in ${M0BOY_PGO_DIR}, run a generate build first")
    endif()
    set(_pgo -fprofile-use=${_data} -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date
             -Wno-backend-plugin)
  endif()
  add_compile_options(${_pgo})
  add_link_options(${_pgo})
else()
  message(FATAL_ERROR "M0BOY_PGO must be off, generate or use")
endif()
