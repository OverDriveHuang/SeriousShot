# Native Mac playback only. The caller loads this module when the negotiated
# Moonlight backend is enabled, then links the interface to each implementation.
set(HDRSHOT_CAST_FFMPEG_ROOT "" CACHE PATH "Explicit FFmpeg SDK root for native cast playback")
if(NOT IS_DIRECTORY "${HDRSHOT_CAST_FFMPEG_ROOT}")
  message(FATAL_ERROR "HDRSHOT_CAST_MOONLIGHT requires HDRSHOT_CAST_FFMPEG_ROOT on macOS")
endif()
file(REAL_PATH "${HDRSHOT_CAST_FFMPEG_ROOT}" _cast_ffmpeg)
add_library(hdrshot_cast_mac_ffmpeg_sdk INTERFACE)
target_include_directories(hdrshot_cast_mac_ffmpeg_sdk SYSTEM INTERFACE "${_cast_ffmpeg}/include")
add_library(hdrshot_cast_mac_ffmpeg INTERFACE)
target_link_libraries(hdrshot_cast_mac_ffmpeg INTERFACE hdrshot_cast_mac_ffmpeg_sdk)
target_compile_definitions(hdrshot_cast_mac_ffmpeg INTERFACE HDRSHOT_CAST_MOONLIGHT=1)
target_sources(hdrshot_cast_mac_ffmpeg INTERFACE
  "${CMAKE_CURRENT_LIST_DIR}/../../src/platform/macos/macos_cast_ffmpeg.mm")

if(CMAKE_OSX_ARCHITECTURES)
  set(_cast_ffmpeg_archs "${CMAKE_OSX_ARCHITECTURES}")
else()
  set(_cast_ffmpeg_archs "${CMAKE_SYSTEM_PROCESSOR}")
endif()
if(NOT _cast_ffmpeg_archs)
  message(FATAL_ERROR "Cannot determine the target architecture of the Mac cast FFmpeg SDK")
endif()
foreach(_cast_lib IN ITEMS avcodec avutil)
  file(REAL_PATH "${_cast_ffmpeg}/lib/lib${_cast_lib}.dylib" _cast_dylib)
  set(_cast_headers "${_cast_ffmpeg}/include/lib${_cast_lib}")
  cmake_path(IS_PREFIX _cast_ffmpeg "${_cast_dylib}" NORMALIZE _cast_inside_root)
  if(NOT _cast_inside_root OR NOT EXISTS "${_cast_dylib}" OR
     NOT EXISTS "${_cast_headers}/${_cast_lib}.h")
    message(FATAL_ERROR "Missing ${_cast_lib} headers or dylib under HDRSHOT_CAST_FFMPEG_ROOT")
  endif()
  execute_process(COMMAND /usr/bin/lipo -verify_arch ${_cast_ffmpeg_archs} "${_cast_dylib}"
    RESULT_VARIABLE _cast_wrong_arch ERROR_VARIABLE _cast_lipo_error)
  if(NOT _cast_wrong_arch EQUAL 0)
    message(FATAL_ERROR "Mac cast FFmpeg ${_cast_lib} architecture check failed: ${_cast_lipo_error}")
  endif()

  # AVFrame is part of the source contract. Keep the dylib and the exact header
  # version together, including when libav's unversioned file is a symlink.
  string(TOUPPER "${_cast_lib}" _cast_define)
  file(READ "${_cast_headers}/version.h" _cast_versions)
  if(EXISTS "${_cast_headers}/version_major.h")
    file(READ "${_cast_headers}/version_major.h" _cast_major)
    string(APPEND _cast_versions "\n${_cast_major}")
  endif()
  set(_cast_version_parts "")
  foreach(_cast_part IN ITEMS MAJOR MINOR MICRO)
    string(REGEX MATCH "#define[ \t]+LIB${_cast_define}_VERSION_${_cast_part}[ \t]+([0-9]+)"
      _cast_found "${_cast_versions}")
    if(NOT _cast_found)
      message(FATAL_ERROR "Cannot read the ${_cast_lib} header version under HDRSHOT_CAST_FFMPEG_ROOT")
    endif()
    list(APPEND _cast_version_parts "${CMAKE_MATCH_1}")
  endforeach()
  list(JOIN _cast_version_parts "." _cast_version)
  execute_process(COMMAND /usr/bin/otool -l "${_cast_dylib}" RESULT_VARIABLE _cast_otool_status
    OUTPUT_VARIABLE _cast_load_commands)
  string(REPLACE "." "[.]" _cast_version_pattern "${_cast_version}")
  list(GET _cast_version_parts 0 _cast_abi)
  if(NOT _cast_otool_status EQUAL 0 OR NOT
     _cast_load_commands MATCHES "cmd LC_ID_DYLIB[^\n]*\n[^\n]*\n +name @rpath/lib${_cast_lib}[.]${_cast_abi}[.]dylib[^\n]*\n[^\n]*\n +current version ${_cast_version_pattern}(\n| )")
    message(FATAL_ERROR "Mac cast FFmpeg ${_cast_lib} requires a matching ${_cast_version} @rpath dylib")
  endif()
  target_link_libraries(hdrshot_cast_mac_ffmpeg_sdk INTERFACE "${_cast_dylib}")
endforeach()

# The absolute build-time libraries above supply CMake's developer RPATH.
# A relocatable bundle needs its separately verified runtime closure.

function(hdrshot_add_macos_cast_ffmpeg_tests)
  add_executable(hdrshot_macos_cast_ffmpeg_tests tests/macos_cast_ffmpeg_tests.mm)
  target_include_directories(hdrshot_macos_cast_ffmpeg_tests PRIVATE tests)
  target_link_libraries(hdrshot_macos_cast_ffmpeg_tests PRIVATE hdrshot_cast_mac_ffmpeg hdrshot_cast_native)
  target_compile_options(hdrshot_macos_cast_ffmpeg_tests PRIVATE -fobjc-arc)
  set_target_properties(hdrshot_macos_cast_ffmpeg_tests PROPERTIES
    OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON)
  add_test(NAME hdrshot_macos_cast_ffmpeg_tests COMMAND hdrshot_macos_cast_ffmpeg_tests)

  add_library(hdrshot_macos_cast_ffmpeg_faults SHARED tests/macos_cast_ffmpeg_faults.mm)
  target_link_libraries(hdrshot_macos_cast_ffmpeg_faults PRIVATE hdrshot_cast_mac_ffmpeg_sdk
    "-framework CoreMedia" "-framework VideoToolbox")
  set_target_properties(hdrshot_macos_cast_ffmpeg_faults PROPERTIES
    OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON)
  add_dependencies(hdrshot_macos_cast_ffmpeg_tests hdrshot_macos_cast_ffmpeg_faults)
  foreach(_case IN ITEMS startup mid-gop delayed bad-pts)
    set(_args "--${_case}")
    if(_case STREQUAL "startup")
      set(_args "")
    endif()
    add_test(NAME hdrshot_macos_cast_ffmpeg_${_case}
      COMMAND ${CMAKE_COMMAND} -E env
        "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:hdrshot_macos_cast_ffmpeg_faults>"
        "HDRSHOT_TEST_FAULT=${_case}" $<TARGET_FILE:hdrshot_macos_cast_ffmpeg_tests> ${_args})
  endforeach()
  set_tests_properties(hdrshot_macos_cast_ffmpeg_mid-gop PROPERTIES SKIP_RETURN_CODE 77)
endfunction()
