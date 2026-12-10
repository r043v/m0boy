# Link-time and profile-guided optimisation and the CPU level, shared by the m0boy host tree and by
# every host project m0recomp generates (the recompiler embeds this file, so it
# must stay self-contained: no return(), no path next to it).
#
#   M0BOY_LTO   ON by default.
#   M0BOY_ARCH  auto (default): x86-64-v3 (AVX2, BMI2) when the building machine
#               runs it, so the renderers handle twice the pixels an instruction.
#               off: the compiler's default, for a binary meant for older PCs.
#               Anything else is passed to -march=.
#   M0BOY_PGO   off, generate or use; gcc or clang, trained on the run of your choice:
#     cmake -B build -DM0BOY_PGO=generate . && cmake --build build
#     build/<host> <rom> --frames 3000          (play what matters: this is the training run)
#     cmake -B build -DM0BOY_PGO=use . && cmake --build build --clean-first
# Both stages must share the build directory (gcc names the profiles after the objects).
# Code the training run never reached is still optimised normally.
# (cmake/pgo.cmake is the one-command gcc build of the tree trained on its CTest suite.)
option(M0BOY_LTO "Link-time optimisation of the host binaries" ON)
set(M0BOY_PGO "off" CACHE STRING "Profile-guided optimisation: off, generate or use")
set_property(CACHE M0BOY_PGO PROPERTY STRINGS off generate use)
set(M0BOY_PGO_DIR "${CMAKE_BINARY_DIR}/pgo" CACHE PATH "Profile directory for M0BOY_PGO")

set(M0BOY_ARCH "auto" CACHE STRING "CPU level of the host binaries: auto, off or a -march value")
set(_arch "")
if(M0BOY_ARCH STREQUAL "auto")
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND NOT CMAKE_CROSSCOMPILING
     AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    include(CheckCSourceRuns)
    check_c_source_runs("int main(void) { __builtin_cpu_init();
      return !(__builtin_cpu_supports(\"avx2\") && __builtin_cpu_supports(\"bmi2\") && __builtin_cpu_supports(\"fma\")); }"
      M0BOY_HOST_X86_64_V3)
    if(M0BOY_HOST_X86_64_V3)
      set(_arch x86-64-v3)
    endif()
  endif()
elseif(NOT M0BOY_ARCH STREQUAL "off")
  set(_arch "${M0BOY_ARCH}")
endif()
if(_arch)
  # no fused multiply-add: floating point must give what every other build gives
  add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-march=${_arch}> $<$<COMPILE_LANGUAGE:C,CXX>:-ffp-contract=off>)
  add_link_options(-march=${_arch})
endif()

if(M0BOY_LTO AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
  include(CheckIPOSupported)
  check_ipo_supported(RESULT M0BOY_HAS_LTO)
  if(M0BOY_HAS_LTO)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
  endif()
endif()

if(NOT M0BOY_PGO STREQUAL "off")
  if(NOT CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "M0BOY_PGO needs gcc or clang")
  endif()
  if(M0BOY_PGO STREQUAL "generate")
    file(MAKE_DIRECTORY "${M0BOY_PGO_DIR}")
    set(_pgo -fprofile-generate=${M0BOY_PGO_DIR})
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
      list(APPEND _pgo -fprofile-update=prefer-atomic)
    endif()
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
  else()
    message(FATAL_ERROR "M0BOY_PGO must be off, generate or use")
  endif()
  add_compile_options(${_pgo})
  add_link_options(${_pgo})
endif()
