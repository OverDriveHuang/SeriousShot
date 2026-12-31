# The caller includes this module only when the negotiated Moonlight path is
# enabled. It deliberately uses a local, pinned source tree.
include_guard(GLOBAL)
set(HDRSHOT_CAST_MOON_ROOT "" CACHE PATH "Pinned local moonlight-common-c source checkout")
if(NOT IS_ABSOLUTE "${HDRSHOT_CAST_MOON_ROOT}" OR NOT IS_DIRECTORY "${HDRSHOT_CAST_MOON_ROOT}")
  message(FATAL_ERROR "HDRSHOT_CAST_MOON_ROOT must name the absolute pinned Moonlight checkout")
endif()
file(REAL_PATH "${HDRSHOT_CAST_MOON_ROOT}" moon_root)

# An explicit SDK root keeps both headers and the static library out of
# find_package's system and user search paths.
set(HDRSHOT_CAST_OPUS_ROOT "" CACHE STRING "Absolute local static Opus 1.6.1 SDK root")
if(NOT IS_ABSOLUTE "${HDRSHOT_CAST_OPUS_ROOT}")
  message(FATAL_ERROR "HDRSHOT_CAST_OPUS_ROOT must be an absolute Opus 1.6.1 SDK path")
endif()
file(REAL_PATH "${HDRSHOT_CAST_OPUS_ROOT}" ssm_opus_root)
set(ssm_opus_include "${ssm_opus_root}/include/opus")
if(MSVC)
  set(ssm_opus_library "${ssm_opus_root}/lib/opus.lib")
else()
  set(ssm_opus_library "${ssm_opus_root}/lib/libopus.a")
endif()
foreach(path IN ITEMS "${ssm_opus_include}/opus.h" "${ssm_opus_include}/opus_defines.h"
                      "${ssm_opus_include}/opus_types.h" "${ssm_opus_library}")
  if(NOT EXISTS "${path}" OR IS_DIRECTORY "${path}")
    message(FATAL_ERROR "Missing static Opus 1.6.1 SDK file: ${path}")
  endif()
endforeach()
file(READ "${ssm_opus_library}" ssm_opus_magic LIMIT 8 HEX)
if(NOT ssm_opus_magic STREQUAL "213c617263683e0a")
  message(FATAL_ERROR "Expected an Opus static archive: ${ssm_opus_library}")
endif()
if(MSVC)
  # An MSVC import library is also a COFF archive with the same .lib suffix.
  file(STRINGS "${ssm_opus_library}" ssm_opus_import LIMIT_COUNT 1
    REGEX "__IMPORT_DESCRIPTOR_|__imp_opus_")
  if(ssm_opus_import)
    message(FATAL_ERROR "Opus DLL import library is not a static Opus SDK")
  endif()
endif()

find_package(Git REQUIRED)
function(hdrshot_verify_moon_checkout directory revision)
  execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${directory}" rev-parse HEAD
    OUTPUT_VARIABLE actual OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE rev_status ERROR_QUIET)
  execute_process(COMMAND "${GIT_EXECUTABLE}" --no-optional-locks -C "${directory}"
      status --porcelain --untracked-files=all --ignore-submodules=none
    OUTPUT_VARIABLE changes OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE status_result ERROR_QUIET)
  if(NOT rev_status STREQUAL "0" OR NOT actual STREQUAL revision OR
     NOT status_result STREQUAL "0" OR NOT changes STREQUAL "")
    message(FATAL_ERROR "Expected clean local Moonlight dependency ${directory} at ${revision}")
  endif()
endfunction()

hdrshot_verify_moon_checkout("${moon_root}" "b9260364ceec3cdf41cd617aab11a7a0bdbdbc6c")
hdrshot_verify_moon_checkout("${moon_root}/nanors" "5c1685d972b1b8c9d1d11891d13b446b38d37415")
hdrshot_verify_moon_checkout("${moon_root}/enet" "dc2b340ad5014bdda041b331a118410569475e04")

enable_language(C)
find_package(Threads REQUIRED)
set(ssm_source "${CMAKE_CURRENT_LIST_DIR}/../../src/cast/moon")
set(ssm_generated "${CMAKE_CURRENT_BINARY_DIR}/hdrshot_cast_moon_generated")
file(MAKE_DIRECTORY "${ssm_generated}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${ssm_source}/depacketizer.patch" "${moon_root}/src/VideoDepacketizer.c")
# Normalize checkout CRLF. file(CONFIGURE) appends the final newline.
file(READ "${moon_root}/src/VideoDepacketizer.c" ssm_depacketizer)
string(REPLACE "\r\n" "\n" ssm_depacketizer "${ssm_depacketizer}")
string(REGEX REPLACE "\n$" "" ssm_depacketizer "${ssm_depacketizer}")
file(CONFIGURE OUTPUT "${ssm_generated}/VideoDepacketizer.c"
  CONTENT "@ssm_depacketizer@" @ONLY NEWLINE_STYLE LF)
unset(ssm_depacketizer)
file(READ "${ssm_source}/depacketizer.patch" ssm_patch)
string(REPLACE "\r\n" "\n" ssm_patch "${ssm_patch}")
string(REGEX REPLACE "\n$" "" ssm_patch "${ssm_patch}")
file(CONFIGURE OUTPUT "${ssm_generated}/depacketizer.patch"
  CONTENT "@ssm_patch@" @ONLY NEWLINE_STYLE LF)
unset(ssm_patch)
execute_process(COMMAND "${GIT_EXECUTABLE}" apply --no-index --whitespace=nowarn
    "${ssm_generated}/depacketizer.patch"
  WORKING_DIRECTORY "${ssm_generated}" RESULT_VARIABLE patch_status ERROR_VARIABLE patch_error)
if(NOT patch_status STREQUAL "0")
  message(FATAL_ERROR "Pinned Moonlight depacketizer patch failed: ${patch_error}")
endif()

add_library(hdrshot_cast_moon SHARED
  "${ssm_source}/ssm_hevc.c"
  "${ssm_source}/ssm_opus.c"
  "${ssm_source}/ssm_packet.c"
  "${ssm_source}/ssm_receiver.c"
  "${ssm_source}/ssm_platform.c"
  "${ssm_generated}/VideoDepacketizer.c"
  "${moon_root}/src/RtpVideoQueue.c"
  "${moon_root}/src/ByteBuffer.c"
  "${moon_root}/src/LinkedBlockingQueue.c"
  "${moon_root}/nanors/rs.c"
  "${moon_root}/nanors/deps/obl/oblas_common.c"
  "${moon_root}/nanors/deps/obl/oblas_lite.c"
)
set_target_properties(hdrshot_cast_moon PROPERTIES
  OUTPUT_NAME hdrshot_cast_moon C_VISIBILITY_PRESET hidden
  C_STANDARD 11 C_STANDARD_REQUIRED YES WINDOWS_EXPORT_ALL_SYMBOLS OFF)
target_compile_definitions(hdrshot_cast_moon PRIVATE SSM_BUILDING_LIBRARY HAS_SOCKLEN_T)
target_include_directories(hdrshot_cast_moon PUBLIC "${ssm_source}")
target_include_directories(hdrshot_cast_moon SYSTEM PRIVATE
  "${ssm_opus_include}"
  "${moon_root}/src" "${moon_root}/enet/include" "${moon_root}/nanors"
  "${moon_root}/nanors/deps" "${moon_root}/nanors/deps/obl")
target_link_libraries(hdrshot_cast_moon PRIVATE Threads::Threads "${ssm_opus_library}")
if(APPLE)
  target_link_options(hdrshot_cast_moon PRIVATE "LINKER:-exported_symbol,_ssm_*")
endif()
if(MSVC)
  target_compile_options(hdrshot_cast_moon PRIVATE /experimental:c11atomics /ULC_DEBUG)
else()
  target_compile_options(hdrshot_cast_moon PRIVATE -ULC_DEBUG)
endif()
