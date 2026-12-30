# Which processor a Windows program was built for.

# Sets RESULT to x64, arm64, or "unknown (<machine bytes>)".
function(kr_pe_processor FILE RESULT)
  # The PE header starts where the four little-endian bytes at 60 say.
  file(READ "${FILE}" KR_OFFSET OFFSET 60 LIMIT 4 HEX)
  string(REGEX REPLACE "^(..)(..)(..)(..)$" "0x\\4\\3\\2\\1" KR_OFFSET "${KR_OFFSET}")
  math(EXPR KR_OFFSET "${KR_OFFSET} + 4")
  file(READ "${FILE}" KR_MACHINE OFFSET ${KR_OFFSET} LIMIT 2 HEX)
  if(KR_MACHINE STREQUAL "6486")
    set(${RESULT} "x64" PARENT_SCOPE)
  elseif(KR_MACHINE STREQUAL "64aa")
    set(${RESULT} "arm64" PARENT_SCOPE)
  else()
    set(${RESULT} "unknown (${KR_MACHINE})" PARENT_SCOPE)
  endif()
endfunction()
