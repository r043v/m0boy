# gbl_config.h of a runtime that takes its ROM at run time, for one cartridge shape.
function(m0boy_gb_config path mbc eram cgb)
  if(cgb)
    set(cgbdef "#define GBL_CGB 1\n")
  else()
    set(cgbdef "")
  endif()
  file(CONFIGURE OUTPUT ${path} CONTENT "\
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
#define GBL_TITLE \"M0BOY\"
#endif
")
endfunction()
