# Build-time half of m0boy_gb_variants() (cmake/gb_variants.cmake), run with cmake -P:
# compile the Game Boy runtime once per cartridge shape, clone each shape into
# several independent instances (objcopy --redefine-syms from the objects' own
# symbol list, libc calls untouched), archive everything.
#
# In: M0GB_SRC M0GB_OUT M0GB_LIB CMAKE_C_COMPILER BASE_FLAGS M0GB_VARIANTS
#     (comma-separated MBC:ERAM) M0GB_INSTANCES M0GB_CGB M0GB_DEFINES
#     M0GB_CPU_DEFINES (both comma-separated) M0GB_HOOK_PREFIX M0GB_PATCH
#
# M0GB_PATCH is the host's own change to the runtime (movie-sync quirks of the
# recording emulators, for instance: not hardware behaviour, so not part of
# m0boy).  It is applied to a copy of the sources in the build tree.

set(SOURCES gbl_core.c gbl_cpu.c gbl_ppu.c gbl_apu.c)
# the headers the runtime shares with the other consoles (before M0GB_SRC
# is redirected to the patched copy)
get_filename_component(M0GB_COMMON "${M0GB_SRC}/../../common/runtime" ABSOLUTE)
separate_arguments(BASE_FLAGS UNIX_COMMAND "${BASE_FLAGS}")
# Clang cannot do this script's GCC-style partial link (`-flinker-output=nolto-rel`, a GNU
# linker option): without LTO the per-file objects are ordinary and objcopy works, so the
# GB machine simply keeps the profile flags (PGO trains it the same) and loses only LTO
# when the tree is built with clang (embedded in m0boy).
execute_process(COMMAND ${CMAKE_C_COMPILER} --version OUTPUT_VARIABLE cc_ver ERROR_QUIET)
if(cc_ver MATCHES "clang")
  foreach(flag ${BASE_FLAGS})
    if(flag MATCHES "^@")
      string(SUBSTRING "${flag}" 1 -1 rsp)
      file(READ "${rsp}" rsp_flags)
      string(REPLACE "\n" ";" rsp_list "${rsp_flags}")
      string(REPLACE " " ";" rsp_list "${rsp_list}")
      list(FILTER rsp_list EXCLUDE REGEX "^(-flto|$)")
      list(JOIN rsp_list " " rsp_flags)
      set(nolto_rsp "${M0GB_OUT}/gen_nolto.rsp")
      file(WRITE "${nolto_rsp}" "${rsp_flags}\n")
      list(REMOVE_ITEM BASE_FLAGS "${flag}")
      list(APPEND BASE_FLAGS "@${nolto_rsp}")
    else()
      list(FILTER BASE_FLAGS EXCLUDE REGEX "^-flto")
    endif()
  endforeach()
  set(M0GB_NO_MERGE 1)
endif()
file(MAKE_DIRECTORY ${M0GB_OUT})
if(M0GB_PATCH)
  set(rt ${M0GB_OUT}/runtime)
  file(REMOVE_RECURSE ${rt})
  file(COPY ${M0GB_SRC}/ DESTINATION ${rt})
  execute_process(COMMAND patch -p1 --no-backup-if-mismatch -s -i ${M0GB_PATCH}
    WORKING_DIRECTORY ${rt} RESULT_VARIABLE r OUTPUT_VARIABLE out ERROR_VARIABLE out)
  if(NOT r EQUAL 0)
    message(FATAL_ERROR "gb_variants: ${M0GB_PATCH} does not apply to ${M0GB_SRC} \
(the runtime changed: refresh the patch)\n${out}")
  endif()
  set(M0GB_SRC ${rt})
endif()
# the variant list travels comma-separated (semicolons cannot survive the
# shell ninja runs the command through)
string(REPLACE "," ";" M0GB_VARIANTS "${M0GB_VARIANTS}")
string(REPLACE "," ";" M0GB_DEFINES "${M0GB_DEFINES}")
string(REPLACE "," ";" M0GB_CPU_DEFINES "${M0GB_CPU_DEFINES}")
list(TRANSFORM M0GB_DEFINES PREPEND -D)
list(TRANSFORM M0GB_CPU_DEFINES PREPEND -D)
if(M0GB_HOOK_PREFIX)
  set(sym_regex "^(gbl_|${M0GB_HOOK_PREFIX})|^gbr$")
  set(keep_hooks --keep-global-symbol=${M0GB_HOOK_PREFIX}*)
else()
  set(sym_regex "^gbl_|^gbr$")
  set(keep_hooks "")
endif()

list(LENGTH M0GB_VARIANTS nv)
math(EXPR nv "${nv} - 1")
set(ALL_OBJS "")

foreach(v RANGE ${nv})
  list(GET M0GB_VARIANTS ${v} spec)
  string(REPLACE ":" ";" kv "${spec}")
  list(GET kv 0 mbc)
  list(GET kv 1 eram)
  if(M0GB_CGB)
    set(cgbdef "#define GBL_CGB 1\n")
  else()
    set(cgbdef "")
  endif()
  set(cfg ${M0GB_OUT}/cfg${v})
  file(MAKE_DIRECTORY ${cfg})
  file(WRITE ${cfg}/gbl_config.h "\
#ifndef GBL_CONFIG_H
#define GBL_CONFIG_H
#define GBL_MBC ${mbc}
#define GBL_ROM_BANKS 512
#define GBL_ROM_BANKS_VAR 1
${cgbdef}#define GBL_ERAM_SIZE ${eram}
#define GBL_ERAM_ON_SD 0
#define GBL_BATTERY 0
#define GBL_RTC 1
#define GBL_ROM_STREAM 0
#define GBL_ROM_PACKED 0
#define GBL_TITLE \"DEEPEEL\"
#endif
")
  set(vobjs "")
  foreach(src ${SOURCES})
    string(REPLACE ".c" "" base "${src}")
    set(obj ${M0GB_OUT}/v${v}_${base}.o)
    # the interpreter is the only consumer of gbl_rd/gbl_wr, so a host can
    # rename them there to observe every CPU load/store (the definitions in
    # gbl_core.c keep their names, the host's forwarders call them).
    set(hooks "")
    if(src STREQUAL "gbl_cpu.c")
      set(hooks ${M0GB_CPU_DEFINES})
    endif()
    execute_process(
      COMMAND ${CMAKE_C_COMPILER} -c -O2 -w -fno-stack-protector
        -I${M0GB_SRC} -I${cfg} -I${M0GB_COMMON}
        ${M0GB_DEFINES}
        ${hooks}
        ${BASE_FLAGS}
        ${M0GB_SRC}/${src} -o ${obj}
      RESULT_VARIABLE r)
    if(NOT r EQUAL 0)
      message(FATAL_ERROR "gb_variants: compile failed (${src}, variant ${v} = MBC${mbc}/${eram})")
    endif()
    list(APPEND vobjs ${obj})
  endforeach()

  # with -flto: the variant is optimised across its files here, into one ordinary object (objcopy cannot
  # rename symbols inside LTO bytecode)
  if(NOT M0GB_NO_MERGE AND (BASE_FLAGS MATCHES "-flto" OR BASE_FLAGS MATCHES "^@"))
    set(obj ${M0GB_OUT}/v${v}_all.o)
    execute_process(COMMAND ${CMAKE_C_COMPILER} -r -nostdlib -O2 ${BASE_FLAGS} -flinker-output=nolto-rel ${vobjs} -o ${obj}
      RESULT_VARIABLE r)
    if(NOT r EQUAL 0)
      message(FATAL_ERROR "gb_variants: partial link failed (variant ${v})")
    endif()
    # the merged object also exports compiler-made names (gcov constructors...): only the runtime's stay global
    execute_process(COMMAND objcopy --wildcard --keep-global-symbol=gbl_* ${keep_hooks} --keep-global-symbol=gbr ${obj}
      RESULT_VARIABLE r)
    if(NOT r EQUAL 0)
      message(FATAL_ERROR "gb_variants: symbol localisation failed (variant ${v})")
    endif()
    set(vobjs ${obj})
  endif()

  # every gbl_*/dp_gbl_*/gbr symbol (defined here or cross-object), leaving
  # libc alone: those are the names the instance prefix must rewrite.
  string(JOIN " " vobjs_sp ${vobjs})
  set(syms ${M0GB_OUT}/v${v}_syms.txt)
  execute_process(
    COMMAND sh -c "nm --defined-only ${vobjs_sp} | awk '\$2~/^[TDRBWVG]\$/{print \$3}'; nm -u ${vobjs_sp} | awk '{print \$2}'"
    COMMAND grep -E "${sym_regex}"
    COMMAND sort -u
    OUTPUT_FILE ${syms}
    RESULT_VARIABLE r)
  if(NOT r EQUAL 0)
    message(FATAL_ERROR "gb_variants: symbol collection failed (variant ${v})")
  endif()

  math(EXPR last "${M0GB_INSTANCES} - 1")
  foreach(i RANGE ${last})
    set(pfx v${v}m${i}_)
    set(redef ${M0GB_OUT}/v${v}m${i}_redef.txt)
    execute_process(
      COMMAND awk -v p=${pfx} "{print \$1 \" \" p \$1}" ${syms}
      OUTPUT_FILE ${redef})
    foreach(obj ${vobjs})
      get_filename_component(base ${obj} NAME)
      string(REPLACE "v${v}_" "" base "${base}")
      set(out ${M0GB_OUT}/${pfx}${base})
      execute_process(COMMAND objcopy --redefine-syms=${redef} ${obj} ${out})
      list(APPEND ALL_OBJS ${out})
    endforeach()
  endforeach()
endforeach()

execute_process(COMMAND ar rcs ${M0GB_LIB} ${ALL_OBJS} RESULT_VARIABLE r)
if(NOT r EQUAL 0)
  message(FATAL_ERROR "gb_variants: ar failed")
endif()
