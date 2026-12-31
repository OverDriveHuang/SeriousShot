# Windows implementation of the shared cast ports. The recording tap itself
# stays in hdrshot_windows_recording to reuse the exact recording pipeline.
# The host declares the recording target after the shared cast libraries.
cmake_language(DEFER CALL target_link_libraries hdrshot_windows_recording PRIVATE wtsapi32)
add_library(hdrshot_cast_native STATIC
    src/platform/windows/windows_cast_audio.cpp
    src/platform/windows/windows_cast_neighbor.cpp
    src/platform/windows/windows_cast_player.cpp
    src/platform/windows/windows_cast_worker.cpp
    src/platform/windows/windows_cast_video.cpp)
target_include_directories(hdrshot_cast_native PUBLIC src)
target_compile_definitions(hdrshot_cast_native PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(hdrshot_cast_native
    PUBLIC Qt6::Widgets
    PRIVATE hdrshot_windows_capture hdrshot_windows_display_transform hdrshot_windows_icc
            d3d11 dxgi d3dcompiler dcomp d2d1 windowsapp mfplat mfuuid ole32 uuid user32 iphlpapi ws2_32)
if(MSVC)
  target_link_libraries(hdrshot_cast_native PRIVATE delayimp)
  target_link_options(hdrshot_cast_native INTERFACE /DELAYLOAD:mfplat.dll)
endif()
hdrshot_enable_warnings(hdrshot_cast_native)

if(HDRSHOT_CAST_MOONLIGHT)
  set(HDRSHOT_CAST_FFMPEG_ROOT "" CACHE PATH "Pinned Windows x64 FFmpeg SDK root")
  include(CheckCXXSourceCompiles)
  check_cxx_source_compiles([=[
    #if (!defined(_M_X64) && !defined(__x86_64__)) || defined(_M_ARM64EC) || defined(__arm64ec__)
    #error The Windows cast FFmpeg SDK targets x64.
    #endif
    int main() { return 0; }
  ]=] HDRSHOT_CAST_FFMPEG_X64)
  if(NOT HDRSHOT_CAST_FFMPEG_X64 OR NOT HDRSHOT_CAST_FFMPEG_ROOT)
    message(FATAL_ERROR "HDRSHOT_CAST_MOONLIGHT needs the pinned x64 HDRSHOT_CAST_FFMPEG_ROOT")
  endif()
  set(_cast_ffmpeg_headers "${HDRSHOT_CAST_FFMPEG_ROOT}/include/x64")
  set(_cast_ffmpeg_libs "${HDRSHOT_CAST_FFMPEG_ROOT}/lib/x64")
  set(_cast_ffmpeg_bin "${HDRSHOT_CAST_FFMPEG_ROOT}/bin/x64")
  foreach(_required IN ITEMS "${_cast_ffmpeg_headers}/libavcodec/avcodec.h"
      "${_cast_ffmpeg_headers}/libavutil/hwcontext_d3d11va.h"
      "${_cast_ffmpeg_libs}/avcodec.lib" "${_cast_ffmpeg_libs}/avutil.lib"
      "${_cast_ffmpeg_bin}/avcodec-63.dll" "${_cast_ffmpeg_bin}/avutil-61.dll"
      "${_cast_ffmpeg_bin}/dav1d.dll")
    if(NOT EXISTS "${_required}")
      message(FATAL_ERROR "Missing Windows cast FFmpeg SDK file: ${_required}")
    endif()
  endforeach()
  add_library(hdrshot_cast_ffmpeg INTERFACE)
  target_include_directories(hdrshot_cast_ffmpeg SYSTEM INTERFACE "${_cast_ffmpeg_headers}")
  target_link_libraries(hdrshot_cast_ffmpeg INTERFACE "${_cast_ffmpeg_libs}/avcodec.lib"
    "${_cast_ffmpeg_libs}/avutil.lib")
  target_link_libraries(hdrshot_cast_native PRIVATE hdrshot_cast_ffmpeg)
  target_compile_definitions(hdrshot_cast_native PUBLIC HDRSHOT_CAST_MOONLIGHT=1)
  cmake_language(DEFER CALL target_compile_definitions hdrshot_windows_recording PUBLIC HDRSHOT_CAST_MOONLIGHT=1)
  # Windows app and CTest executables share the native runtime output directory.
  add_custom_target(hdrshot_cast_ffmpeg_runtime
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:hdrshot_windows_app>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_cast_ffmpeg_bin}/avcodec-63.dll"
      "${_cast_ffmpeg_bin}/avutil-61.dll" "${_cast_ffmpeg_bin}/dav1d.dll"
      "$<TARGET_FILE_DIR:hdrshot_windows_app>"
    VERBATIM)
  add_dependencies(hdrshot_cast_native hdrshot_cast_ffmpeg_runtime)

  if(TARGET hdrshot_cast_moon_tests)
    set_target_properties(hdrshot_cast_moon_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:hdrshot_cast_moon>")
  endif()
  # The Python sidecar's bytes are stable across checkout line-ending styles.
  # Its sibling worker and Python runtime are staged by the existing workflow.
  set(_cast_ssm_sidecar "${CMAKE_CURRENT_BINARY_DIR}/cast-win-normalized/ssm_transport.py")
  configure_file("${PROJECT_SOURCE_DIR}/src/cast/ssm_transport.py" "${_cast_ssm_sidecar}"
    @ONLY NEWLINE_STYLE LF)
  add_custom_target(hdrshot_cast_moon_runtime
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:hdrshot_windows_app>/cast"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_cast_ssm_sidecar}"
      "$<TARGET_FILE:hdrshot_cast_moon>" "$<TARGET_FILE_DIR:hdrshot_windows_app>/cast"
    VERBATIM)
  add_dependencies(hdrshot_cast_moon_runtime hdrshot_cast_moon)
  add_dependencies(hdrshot_cast_native hdrshot_cast_moon_runtime)
endif()

if(BUILD_TESTING)
  # Manual, explicitly opted-in synthetic preview. Never run by CTest.
  add_executable(hdrshot_windows_cast_visible EXCLUDE_FROM_ALL tests/windows_cast_visible.cpp)
  add_dependencies(hdrshot_windows_cast_visible hdrshot_i18n_lrelease)
  qt_add_resources(hdrshot_windows_cast_visible "cast_viewer_languages"
      PREFIX "/seriousshot/i18n" BASE "${CMAKE_CURRENT_BINARY_DIR}"
      FILES "${CMAKE_CURRENT_BINARY_DIR}/seriousshot_en.qm"
            "${CMAKE_CURRENT_BINARY_DIR}/seriousshot_zh_CN.qm")
  target_compile_definitions(hdrshot_windows_cast_visible PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN HDRSHOT_CAST_COUNT_PRESENTS)
  target_link_libraries(hdrshot_windows_cast_visible PRIVATE hdrshot_qt_settings hdrshot_cast_native
      hdrshot_windows_capture wtsapi32)
  hdrshot_enable_warnings(hdrshot_windows_cast_visible)
  # Consumes framed synthetic media on stdin. Invoked by windows_cast_pipe.py.
  add_executable(hdrshot_windows_cast_pipe_tests EXCLUDE_FROM_ALL tests/windows_cast_pipe_tests.cpp)
  target_compile_definitions(hdrshot_windows_cast_pipe_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(hdrshot_windows_cast_pipe_tests PRIVATE hdrshot_cast_native Qt6::Network)
  hdrshot_enable_warnings(hdrshot_windows_cast_pipe_tests)
  # Opt-in hardware matrix. No capture, network, audio endpoint or visible surface.
  add_executable(hdrshot_windows_cast_pacing_tests EXCLUDE_FROM_ALL tests/windows_cast_pacing.cpp)
  target_compile_definitions(hdrshot_windows_cast_pacing_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(hdrshot_windows_cast_pacing_tests PRIVATE hdrshot_windows_recording
      hdrshot_windows_qt_ports hdrshot_cast_transport hdrshot_cast_native VPL d3d11 dxgi d3dcompiler
      windowsapp mfplat mfuuid ole32 uuid)
  hdrshot_enable_warnings(hdrshot_windows_cast_pacing_tests)
  foreach(component IN ITEMS audio neighbor player retire video sender protection encode surface)
    set(cast_test "hdrshot_windows_cast_${component}_tests")
    add_executable(${cast_test} tests/windows_cast_${component}_tests.cpp)
    target_compile_definitions(${cast_test} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    if(component STREQUAL "encode")
      target_link_libraries(${cast_test} PRIVATE hdrshot_windows_recording hdrshot_windows_qt_ports
          hdrshot_cast_transport VPL d3d11 dxgi d3dcompiler windowsapp)
    elseif(component STREQUAL "sender" OR component STREQUAL "protection")
      target_link_libraries(${cast_test} PRIVATE hdrshot_windows_recording hdrshot_windows_qt_ports)
    else()
      target_link_libraries(${cast_test} PRIVATE hdrshot_cast_native)
    endif()
    hdrshot_enable_warnings(${cast_test})
    add_test(NAME ${cast_test} COMMAND ${cast_test})
    set_tests_properties(${cast_test} PROPERTIES TIMEOUT 40)
  endforeach()
  set_tests_properties(hdrshot_windows_cast_video_tests hdrshot_windows_cast_encode_tests
      PROPERTIES SKIP_RETURN_CODE 77)
  # Converter only. An unavailable hardware encoder cannot skip this check.
  add_test(NAME hdrshot_windows_cast_hdr_reference_white_tests
      COMMAND hdrshot_windows_cast_encode_tests --hdr-reference-white)
  set_tests_properties(hdrshot_windows_cast_hdr_reference_white_tests PROPERTIES TIMEOUT 40)
  set_tests_properties(hdrshot_windows_cast_protection_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
  set_tests_properties(hdrshot_windows_cast_surface_tests PROPERTIES
      ENVIRONMENT "QT_QPA_PLATFORM=windows" SKIP_RETURN_CODE 77)
  if(HDRSHOT_CAST_MOONLIGHT)
    foreach(component IN ITEMS player video)
      set(cast_test "hdrshot_windows_cast_moonlight_${component}_tests")
      add_executable(${cast_test} tests/windows_cast_moonlight_${component}_tests.cpp)
      target_compile_definitions(${cast_test} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
      target_link_libraries(${cast_test} PRIVATE hdrshot_cast_native)
      hdrshot_enable_warnings(${cast_test})
      add_test(NAME ${cast_test} COMMAND ${cast_test})
      set_tests_properties(${cast_test} PROPERTIES TIMEOUT 40)
    endforeach()
    target_link_libraries(hdrshot_windows_cast_moonlight_video_tests PRIVATE hdrshot_cast_ffmpeg)
    set_tests_properties(hdrshot_windows_cast_moonlight_video_tests PROPERTIES SKIP_RETURN_CODE 77)
  endif()
endif()
