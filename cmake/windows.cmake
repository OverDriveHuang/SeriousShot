# Native targets only; domain/application/shared Qt remain unchanged.
add_library(hdrshot_windows_color STATIC src/platform/windows/windows_color.cpp)
target_link_libraries(hdrshot_windows_color PUBLIC hdrshot_color hdrshot_frame_cropper hdrshot_annotation_rasterizer)
target_include_directories(hdrshot_windows_color PUBLIC src)
hdrshot_enable_warnings(hdrshot_windows_color)
add_library(hdrshot_windows_icc STATIC src/platform/windows/windows_icc_transform.cpp)
target_include_directories(hdrshot_windows_icc PUBLIC src)
target_link_libraries(hdrshot_windows_icc PUBLIC hdrshot_windows_color PRIVATE d3d11 bcrypt)
target_compile_definitions(hdrshot_windows_icc PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
hdrshot_enable_warnings(hdrshot_windows_icc)
add_library(hdrshot_windows_capture STATIC src/platform/windows/windows_capture.cpp src/platform/windows/windows_capture_preparation.cpp
  src/platform/windows/windows_gpu_source.cpp src/platform/windows/windows_display_mode.cpp)
target_link_libraries(hdrshot_windows_capture PUBLIC hdrshot_windows_color hdrshot_windows_icc hdrshot_capture_progress PRIVATE d3d11 dxgi d3dcompiler windowsapp shcore gdi32 Mscms)
target_compile_definitions(hdrshot_windows_capture PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
hdrshot_enable_warnings(hdrshot_windows_capture)
if(BUILD_TESTING)
  add_executable(hdrshot_windows_capture_lifecycle_tests tests/windows_capture_lifecycle_tests.cpp)
  target_link_libraries(hdrshot_windows_capture_lifecycle_tests PRIVATE hdrshot_windows_capture)
  target_include_directories(hdrshot_windows_capture_lifecycle_tests PRIVATE tests)
  target_compile_definitions(hdrshot_windows_capture_lifecycle_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  hdrshot_enable_warnings(hdrshot_windows_capture_lifecycle_tests)
  add_test(NAME hdrshot_windows_capture_lifecycle_tests COMMAND hdrshot_windows_capture_lifecycle_tests)
  set_tests_properties(hdrshot_windows_capture_lifecycle_tests PROPERTIES TIMEOUT 30)
endif()
add_executable(hdrshot_windows_capture_probe tools/windows_capture_probe.cpp)
target_link_libraries(hdrshot_windows_capture_probe PRIVATE hdrshot_windows_capture dwmapi)
target_compile_definitions(hdrshot_windows_capture_probe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
hdrshot_enable_warnings(hdrshot_windows_capture_probe)
add_library(hdrshot_windows_d3d_export STATIC src/platform/windows/windows_d3d_export.cpp)
target_link_libraries(hdrshot_windows_d3d_export PUBLIC hdrshot_windows_color hdrshot_export_workflow PRIVATE d3d11 dxgi d3dcompiler windowsapp)
target_compile_definitions(hdrshot_windows_d3d_export PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
hdrshot_enable_warnings(hdrshot_windows_d3d_export)
add_library(hdrshot_windows_display_transform STATIC src/platform/windows/windows_display_transform.cpp)
target_link_libraries(hdrshot_windows_display_transform PUBLIC hdrshot_windows_capture PRIVATE d3d11)
target_include_directories(hdrshot_windows_display_transform PUBLIC src)
target_compile_definitions(hdrshot_windows_display_transform PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
hdrshot_enable_warnings(hdrshot_windows_display_transform)
add_library(hdrshot_windows_d3d_presenter STATIC src/platform/windows/windows_d3d_presenter.cpp)
target_link_libraries(hdrshot_windows_d3d_presenter PUBLIC hdrshot_windows_capture hdrshot_export_workflow PRIVATE d3d11 dxgi d3dcompiler dcomp windowsapp)
target_link_libraries(hdrshot_windows_d3d_presenter PUBLIC hdrshot_windows_display_transform)
target_compile_definitions(hdrshot_windows_d3d_presenter PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
hdrshot_enable_warnings(hdrshot_windows_d3d_presenter)
include(cmake/windows_analysis.cmake)
target_link_libraries(hdrshot_windows_analysis PUBLIC hdrshot_windows_display_transform)
if(HDRSHOT_ENABLE_QT_HOST)
  add_library(hdrshot_windows_login_startup STATIC
      src/platform/windows/windows_login_startup_port.cpp
      src/platform/windows/windows_launch_options.cpp)
  target_include_directories(hdrshot_windows_login_startup PUBLIC src)
  target_link_libraries(hdrshot_windows_login_startup PUBLIC hdrshot_core Qt6::Core PRIVATE ole32 shell32 uuid advapi32)
  target_compile_definitions(hdrshot_windows_login_startup PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  hdrshot_enable_warnings(hdrshot_windows_login_startup)
  if(TARGET hdrshot_settings_window_tests)
    target_link_libraries(hdrshot_settings_window_tests PRIVATE hdrshot_windows_login_startup)
  endif()
  add_library(hdrshot_windows_display_state STATIC
      src/platform/windows/windows_display_state_service.cpp
      src/platform/windows/windows_source_display_binding.cpp)
  target_link_libraries(hdrshot_windows_display_state PUBLIC hdrshot_windows_analysis Qt6::Widgets
      PRIVATE CoreMessaging windowsapp advapi32)
  target_compile_definitions(hdrshot_windows_display_state PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  hdrshot_enable_warnings(hdrshot_windows_display_state)
  if(BUILD_TESTING AND HDRSHOT_UPDATE_TESTING)
    add_executable(hdrshot_windows_update_bad_origin_helper tools/update/windows_update_helper.cpp)
    target_link_libraries(hdrshot_windows_update_bad_origin_helper PRIVATE hdrshot_qt_update psapi shell32)
    target_compile_definitions(hdrshot_windows_update_bad_origin_helper PRIVATE
        HDRSHOT_TEST_RECOVERY_ORIGIN_ECHO_FALSE NOMINMAX WIN32_LEAN_AND_MEAN)
  endif()
  if(BUILD_TESTING)
    foreach(_test windows_login_startup windows_launch_options)
      add_executable(hdrshot_${_test}_tests tests/${_test}_tests.cpp)
      target_link_libraries(hdrshot_${_test}_tests PRIVATE hdrshot_windows_login_startup hdrshot_settings_workflow)
      target_include_directories(hdrshot_${_test}_tests PRIVATE tests)
      target_compile_definitions(hdrshot_${_test}_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
      hdrshot_enable_warnings(hdrshot_${_test}_tests)
      add_test(NAME hdrshot_${_test}_tests COMMAND hdrshot_${_test}_tests)
      set_tests_properties(hdrshot_${_test}_tests PROPERTIES TIMEOUT 30)
    endforeach()
  endif()
  add_executable(hdrshot_windows_color_roundtrip_probe tools/windows_color_roundtrip_probe.cpp)
  target_link_libraries(hdrshot_windows_color_roundtrip_probe PRIVATE hdrshot_windows_d3d_presenter
      hdrshot_windows_analysis hdrshot_qt_diagnostics Qt6::Core dwmapi dcomp)
  target_compile_definitions(hdrshot_windows_color_roundtrip_probe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  add_library(hdrshot_windows_qt_ports STATIC src/platform/windows/windows_qt_ports.cpp
      src/platform/windows/windows_qt_save_feedback.cpp
      src/platform/windows/windows_window_mapping.cpp
      src/platform/windows/windows_window_catalog.cpp)
  target_link_libraries(hdrshot_windows_qt_ports PUBLIC hdrshot_windows_capture hdrshot_input_mapper Qt6::Widgets PRIVATE dwmapi ole32 shell32)
  target_compile_definitions(hdrshot_windows_qt_ports PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  hdrshot_enable_warnings(hdrshot_windows_qt_ports)
  if(TARGET hdrshot_save_success_feedback_tests)
    target_link_libraries(hdrshot_save_success_feedback_tests PRIVATE hdrshot_windows_qt_ports)
  endif()
  add_library(hdrshot_windows_qt_analyzer STATIC src/platform/windows/windows_qt_analyzer_controller.cpp)
  target_link_libraries(hdrshot_windows_qt_analyzer PUBLIC hdrshot_analysis_application
      hdrshot_qt_analyzer_ui hdrshot_windows_analysis hdrshot_windows_d3d_export
      hdrshot_windows_display_state
      hdrshot_qt_overlay_ui hdrshot_qt_diagnostics hdrshot_qt_settings
      PRIVATE hdrshot_windows_qt_ports hdrshot_qt_export_preflight)
  target_compile_definitions(hdrshot_windows_qt_analyzer PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  hdrshot_enable_warnings(hdrshot_windows_qt_analyzer)
  add_library(hdrshot_windows_qt_pinned_screenshot STATIC
      src/platform/windows/windows_pinned_decoration.cpp
      src/platform/windows/windows_pinned_gestures.cpp
      src/platform/windows/windows_qt_pinned_screenshot.cpp)
  target_link_libraries(hdrshot_windows_qt_pinned_screenshot PUBLIC
      hdrshot_qt_pinned_screenshot hdrshot_windows_analysis hdrshot_windows_color
      hdrshot_windows_display_state
      PRIVATE windowsapp CoreMessaging dwmapi dcomp d2d1 ole32 uuid)
  target_compile_definitions(hdrshot_windows_qt_pinned_screenshot PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  hdrshot_enable_warnings(hdrshot_windows_qt_pinned_screenshot)
  include("${CMAKE_CURRENT_LIST_DIR}/windows_vpl.cmake")
  add_library(hdrshot_windows_recording STATIC
      src/platform/windows/windows_recording_port.cpp
      src/platform/windows/windows_recording_window.cpp
      src/platform/windows/windows_recording_video.cpp
      src/platform/windows/windows_recording_qsv.cpp
      src/platform/windows/windows_recording_audio.cpp
      src/platform/windows/windows_recording_sources.cpp
      src/platform/windows/windows_recording_mp4.cpp
      src/platform/qt/qt_recording_file.cpp)
  target_link_libraries(hdrshot_windows_recording
      PUBLIC hdrshot_recording_session hdrshot_recording_media Qt6::Widgets
      PRIVATE hdrshot_windows_capture hdrshot_windows_icc hdrshot_cast_transport VPL d3d11 dxgi d3dcompiler
              windowsapp mfplat mfreadwrite mfuuid ole32 uuid)
  target_compile_definitions(hdrshot_windows_recording PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  hdrshot_enable_warnings(hdrshot_windows_recording)
  if(BUILD_TESTING)
    foreach(component IN ITEMS port window video audio qsv spool sources)
      set(test_name "hdrshot_windows_recording_${component}_tests")
      add_executable(${test_name} tests/windows_recording_${component}_tests.cpp)
      target_link_libraries(${test_name} PRIVATE hdrshot_windows_recording hdrshot_windows_qt_ports)
      target_compile_definitions(${test_name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
      hdrshot_enable_warnings(${test_name})
      add_test(NAME ${test_name} COMMAND ${test_name})
      set_tests_properties(${test_name} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 30)
    endforeach()
    target_link_libraries(hdrshot_windows_recording_audio_tests PRIVATE mfplat mfuuid ole32)
    target_link_libraries(hdrshot_windows_recording_spool_tests PRIVATE mfplat mfuuid ole32)
    target_link_libraries(hdrshot_windows_recording_sources_tests PRIVATE mfplat mfuuid ole32)
    target_link_libraries(hdrshot_windows_recording_qsv_tests PRIVATE VPL d3d11 dxgi)
  endif()
  add_executable(hdrshot_windows_app WIN32 tools/windows_app.cpp
      src/platform/windows/windows_capture_cli.cpp)
  add_executable(hdrshot_windows_icon_writer tools/windows_icon_writer.cpp)
  target_include_directories(hdrshot_windows_icon_writer PRIVATE src)
  target_link_libraries(hdrshot_windows_icon_writer PRIVATE Qt6::Widgets)
  set(_hdrshot_windows_icon "${CMAKE_CURRENT_BINARY_DIR}/generated/SeriousShot.ico")
  add_custom_command(OUTPUT "${_hdrshot_windows_icon}"
      COMMAND ${CMAKE_COMMAND} -E env "QT_QPA_PLATFORM=offscreen"
          "PATH=$<TARGET_FILE_DIR:Qt6::Core>\;$ENV{PATH}"
          $<TARGET_FILE:hdrshot_windows_icon_writer> "${_hdrshot_windows_icon}"
      DEPENDS hdrshot_windows_icon_writer VERBATIM)
  add_custom_target(hdrshot_windows_icon DEPENDS "${_hdrshot_windows_icon}")
  add_dependencies(hdrshot_windows_app hdrshot_windows_icon hdrshot_windows_update_helper)
  set(_hdrshot_windows_rc "${CMAKE_CURRENT_BINARY_DIR}/generated/windows_app.rc")
  file(WRITE "${_hdrshot_windows_rc}" "1 ICON \"${_hdrshot_windows_icon}\"\n")
  set_source_files_properties("${_hdrshot_windows_rc}" PROPERTIES OBJECT_DEPENDS "${_hdrshot_windows_icon}")
  target_sources(hdrshot_windows_app PRIVATE "${_hdrshot_windows_rc}")
  set_target_properties(hdrshot_windows_app PROPERTIES OUTPUT_NAME SeriousShot)
  target_link_libraries(hdrshot_windows_app PRIVATE hdrshot_windows_qt_ports hdrshot_windows_d3d_export hdrshot_windows_recording
      hdrshot_windows_login_startup hdrshot_windows_qt_analyzer hdrshot_windows_qt_pinned_screenshot hdrshot_headless_capture hdrshot_qt_update hdrshot_qt_capture_runtime
      hdrshot_windows_d3d_presenter hdrshot_capture_session hdrshot_interaction_controller
      hdrshot_multi_display_preview hdrshot_export_workflow hdrshot_ultra_hdr_codec
      hdrshot_qt_overlay_ui hdrshot_qt_settings hdrshot_qt_diagnostics hdrshot_freetype_text_rasterizer Qt6::Widgets)
  if(MSVC)
    # Screenshots must remain available on Windows without the Media Feature Pack.
    target_link_libraries(hdrshot_windows_app PRIVATE delayimp)
    target_link_options(hdrshot_windows_app PRIVATE /DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll)
  endif()
  target_compile_definitions(hdrshot_windows_app PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  hdrshot_enable_warnings(hdrshot_windows_app)
  add_custom_command(TARGET hdrshot_windows_app POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:hdrshot_windows_app>/assets/fonts"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/NotoSansSC-VF.ttf"
          "$<TARGET_FILE_DIR:hdrshot_windows_app>/assets/fonts/NotoSansSC-VF.ttf")
  if(BUILD_TESTING)
    add_executable(hdrshot_windows_capture_acceptance_tests tests/windows_capture_acceptance_tests.cpp)
    target_link_libraries(hdrshot_windows_capture_acceptance_tests PRIVATE hdrshot_windows_capture hdrshot_qt_capture_runtime hdrshot_qt_diagnostics Qt6::Widgets)
    target_include_directories(hdrshot_windows_capture_acceptance_tests PRIVATE tests)
    target_compile_definitions(hdrshot_windows_capture_acceptance_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    hdrshot_enable_warnings(hdrshot_windows_capture_acceptance_tests)
    add_test(NAME hdrshot_windows_capture_acceptance_tests COMMAND hdrshot_windows_capture_acceptance_tests)
    set_tests_properties(hdrshot_windows_capture_acceptance_tests PROPERTIES TIMEOUT 30)
    add_executable(hdrshot_windows_source_display_tests tests/windows_source_display_tests.cpp)
    target_link_libraries(hdrshot_windows_source_display_tests PRIVATE hdrshot_windows_display_state
        hdrshot_qt_pinned_screenshot hdrshot_analysis_cpu)
    target_include_directories(hdrshot_windows_source_display_tests PRIVATE tests)
    target_compile_definitions(hdrshot_windows_source_display_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    hdrshot_enable_warnings(hdrshot_windows_source_display_tests)
    add_test(NAME hdrshot_windows_source_display_tests COMMAND hdrshot_windows_source_display_tests)
    set_tests_properties(hdrshot_windows_source_display_tests PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 60 RUN_SERIAL TRUE)
    add_executable(hdrshot_windows_display_state_tests tests/windows_display_state_tests.cpp)
    target_link_libraries(hdrshot_windows_display_state_tests PRIVATE hdrshot_windows_display_state)
    target_include_directories(hdrshot_windows_display_state_tests PRIVATE tests)
    target_compile_definitions(hdrshot_windows_display_state_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    hdrshot_enable_warnings(hdrshot_windows_display_state_tests)
    add_test(NAME hdrshot_windows_display_state_tests COMMAND hdrshot_windows_display_state_tests)
    set_tests_properties(hdrshot_windows_display_state_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 60)
    add_executable(hdrshot_windows_exit_safety_tests tests/windows_exit_safety_tests.cpp)
    target_link_libraries(hdrshot_windows_exit_safety_tests PRIVATE hdrshot_windows_qt_ports
        hdrshot_qt_pinned_screenshot hdrshot_analysis_cpu hdrshot_export_workflow)
    target_include_directories(hdrshot_windows_exit_safety_tests PRIVATE tests)
    target_compile_definitions(hdrshot_windows_exit_safety_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    hdrshot_enable_warnings(hdrshot_windows_exit_safety_tests)
    add_test(NAME hdrshot_windows_exit_safety_tests COMMAND hdrshot_windows_exit_safety_tests)
    set_tests_properties(hdrshot_windows_exit_safety_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 60 RUN_SERIAL TRUE)
    add_executable(hdrshot_windows_pinned_gestures_tests tests/windows_pinned_gestures_tests.cpp)
    target_link_libraries(hdrshot_windows_pinned_gestures_tests PRIVATE
        hdrshot_windows_qt_pinned_screenshot hdrshot_analysis_cpu)
    target_include_directories(hdrshot_windows_pinned_gestures_tests PRIVATE tests)
    target_compile_definitions(hdrshot_windows_pinned_gestures_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    hdrshot_enable_warnings(hdrshot_windows_pinned_gestures_tests)
    add_test(NAME hdrshot_windows_pinned_gestures_tests COMMAND hdrshot_windows_pinned_gestures_tests)
    set_tests_properties(hdrshot_windows_pinned_gestures_tests PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 30 RUN_SERIAL TRUE)
    add_executable(hdrshot_windows_pinned_screenshot_tests tests/windows_pinned_screenshot_tests.cpp)
    target_link_libraries(hdrshot_windows_pinned_screenshot_tests PRIVATE
        hdrshot_windows_qt_pinned_screenshot hdrshot_windows_d3d_export hdrshot_analysis_cpu
        hdrshot_ultra_hdr_codec)
    target_include_directories(hdrshot_windows_pinned_screenshot_tests PRIVATE tests)
    target_compile_definitions(hdrshot_windows_pinned_screenshot_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    hdrshot_enable_warnings(hdrshot_windows_pinned_screenshot_tests)
    add_test(NAME hdrshot_windows_pinned_screenshot_tests COMMAND hdrshot_windows_pinned_screenshot_tests)
    set_tests_properties(hdrshot_windows_pinned_screenshot_tests PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 60 RUN_SERIAL TRUE)
    add_test(NAME hdrshot_windows_pinned_desktop_tests COMMAND hdrshot_windows_pinned_screenshot_tests --visual)
    set_tests_properties(hdrshot_windows_pinned_desktop_tests PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 60 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
    add_executable(hdrshot_windows_analyzer_hwnd_smoke_tests tests/windows_analyzer_hwnd_smoke_tests.cpp)
    target_link_libraries(hdrshot_windows_analyzer_hwnd_smoke_tests PRIVATE hdrshot_windows_analysis
        hdrshot_qt_analyzer_ui hdrshot_analysis_cpu hdrshot_windows_qt_analyzer)
    target_include_directories(hdrshot_windows_analyzer_hwnd_smoke_tests PRIVATE tests)
    target_compile_definitions(hdrshot_windows_analyzer_hwnd_smoke_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    add_test(NAME hdrshot_windows_analyzer_hwnd_smoke_tests COMMAND hdrshot_windows_analyzer_hwnd_smoke_tests)
    set_tests_properties(hdrshot_windows_analyzer_hwnd_smoke_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 30 SKIP_RETURN_CODE 77)
    add_test(NAME hdrshot_windows_analyzer_startup_tests COMMAND hdrshot_windows_analyzer_hwnd_smoke_tests --verify-startup)
    set_tests_properties(hdrshot_windows_analyzer_startup_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 90 SKIP_RETURN_CODE 77)
    add_test(NAME hdrshot_windows_analyzer_export_tests COMMAND hdrshot_windows_analyzer_hwnd_smoke_tests --verify-original-exports)
    set_tests_properties(hdrshot_windows_analyzer_export_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 60 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    add_executable(hdrshot_windows_native_input_tests tests/windows_native_input_tests.cpp)
    target_link_libraries(hdrshot_windows_native_input_tests PRIVATE hdrshot_windows_qt_ports
        hdrshot_windows_analysis hdrshot_qt_analyzer_ui hdrshot_analysis_cpu)
    target_include_directories(hdrshot_windows_native_input_tests PRIVATE tests)
    target_compile_definitions(hdrshot_windows_native_input_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    add_test(NAME hdrshot_windows_native_input_tests COMMAND hdrshot_windows_native_input_tests)
    set_tests_properties(hdrshot_windows_native_input_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 45)
    add_executable(hdrshot_windows_overlay_session_tests tests/windows_overlay_session_tests.cpp)
    target_link_libraries(hdrshot_windows_overlay_session_tests PRIVATE hdrshot_windows_qt_ports
        hdrshot_windows_d3d_presenter hdrshot_windows_d3d_export hdrshot_qt_overlay_ui hdrshot_interaction_controller)
    target_include_directories(hdrshot_windows_overlay_session_tests PRIVATE tests)
    target_compile_definitions(hdrshot_windows_overlay_session_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    hdrshot_enable_warnings(hdrshot_windows_overlay_session_tests)
    add_test(NAME hdrshot_windows_overlay_session_tests COMMAND hdrshot_windows_overlay_session_tests)
    set_tests_properties(hdrshot_windows_overlay_session_tests PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 45 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    add_test(NAME hdrshot_windows_overlay_replay_tests COMMAND hdrshot_windows_overlay_session_tests --message-replay)
    set_tests_properties(hdrshot_windows_overlay_replay_tests PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 45 RUN_SERIAL TRUE)
    option(HDRSHOT_TEST_PHYSICAL_DESKTOP "Show test overlays at a Windows monitor seam" OFF)
    if(HDRSHOT_TEST_PHYSICAL_DESKTOP)
      add_test(NAME hdrshot_windows_physical_desktop_replay_tests
          COMMAND hdrshot_windows_overlay_session_tests --physical-desktop-replay)
      set_tests_properties(hdrshot_windows_physical_desktop_replay_tests PROPERTIES
          ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 45 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
    endif()
    add_test(NAME hdrshot_windows_magnifier_screen_tests COMMAND hdrshot_windows_overlay_session_tests --visual-readings)
    set_tests_properties(hdrshot_windows_magnifier_screen_tests PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 45 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    add_test(NAME hdrshot_windows_card_screen_tests COMMAND hdrshot_windows_overlay_session_tests --visual-card-readings)
    set_tests_properties(hdrshot_windows_card_screen_tests PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=windows" TIMEOUT 90 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    add_executable(hdrshot_windows_window_catalog_tests tests/windows_window_catalog_tests.cpp)
    target_link_libraries(hdrshot_windows_window_catalog_tests PRIVATE hdrshot_windows_qt_ports hdrshot_geometry)
    target_include_directories(hdrshot_windows_window_catalog_tests PRIVATE tests)
    target_compile_definitions(hdrshot_windows_window_catalog_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    add_test(NAME hdrshot_windows_window_catalog_tests COMMAND hdrshot_windows_window_catalog_tests)
    set_tests_properties(hdrshot_windows_window_catalog_tests PROPERTIES TIMEOUT 30)
    add_executable(hdrshot_windows_qt_ports_tests tests/windows_qt_ports_tests.cpp)
    target_link_libraries(hdrshot_windows_qt_ports_tests PRIVATE hdrshot_windows_qt_ports shell32)
    target_include_directories(hdrshot_windows_qt_ports_tests PRIVATE tests)
    target_compile_definitions(hdrshot_windows_qt_ports_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    hdrshot_enable_warnings(hdrshot_windows_qt_ports_tests)
    add_test(NAME hdrshot_windows_qt_ports_tests COMMAND hdrshot_windows_qt_ports_tests)
    set_tests_properties(hdrshot_windows_qt_ports_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows")
  endif()
endif()
if(BUILD_TESTING)
  add_executable(hdrshot_windows_display_transform_tests tests/windows_display_transform_tests.cpp)
  target_link_libraries(hdrshot_windows_display_transform_tests PRIVATE hdrshot_windows_display_transform)
  target_include_directories(hdrshot_windows_display_transform_tests PRIVATE tests)
  target_compile_definitions(hdrshot_windows_display_transform_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  add_test(NAME hdrshot_windows_display_transform_tests COMMAND hdrshot_windows_display_transform_tests)
  set_tests_properties(hdrshot_windows_display_transform_tests PROPERTIES TIMEOUT 60)
  add_executable(hdrshot_windows_icc_transform_tests tests/windows_icc_transform_tests.cpp)
  target_link_libraries(hdrshot_windows_icc_transform_tests PRIVATE hdrshot_windows_capture)
  target_include_directories(hdrshot_windows_icc_transform_tests PRIVATE tests)
  target_compile_definitions(hdrshot_windows_icc_transform_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  add_test(NAME hdrshot_windows_icc_transform_tests COMMAND hdrshot_windows_icc_transform_tests)
  set_tests_properties(hdrshot_windows_icc_transform_tests PROPERTIES TIMEOUT 60)
  add_executable(hdrshot_windows_display_mode_tests tests/windows_display_mode_tests.cpp
      src/platform/windows/windows_display_mode.cpp)
  target_include_directories(hdrshot_windows_display_mode_tests PRIVATE src tests)
  add_test(NAME hdrshot_windows_display_mode_tests COMMAND hdrshot_windows_display_mode_tests)
  add_executable(hdrshot_windows_gpu_source_tests tests/windows_gpu_source_tests.cpp)
  target_link_libraries(hdrshot_windows_gpu_source_tests PRIVATE hdrshot_windows_capture hdrshot_export_workflow)
  target_include_directories(hdrshot_windows_gpu_source_tests PRIVATE tests)
  add_test(NAME hdrshot_windows_gpu_source_tests COMMAND hdrshot_windows_gpu_source_tests)
  set_tests_properties(hdrshot_windows_gpu_source_tests PROPERTIES TIMEOUT 30)
  foreach(module IN ITEMS capture d3d_presenter)
    add_executable(hdrshot_windows_${module}_tests tests/windows_${module}_tests.cpp)
    target_link_libraries(hdrshot_windows_${module}_tests PRIVATE hdrshot_windows_${module})
    target_include_directories(hdrshot_windows_${module}_tests PRIVATE tests)
    hdrshot_enable_warnings(hdrshot_windows_${module}_tests)
    add_test(NAME hdrshot_windows_${module}_tests COMMAND hdrshot_windows_${module}_tests)
  endforeach()
  target_link_libraries(hdrshot_windows_capture_tests PRIVATE hdrshot_frame_pipeline)
  target_compile_definitions(hdrshot_windows_capture_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  if(HDRSHOT_ENABLE_QT_HOST)
    target_link_libraries(hdrshot_windows_capture_tests PRIVATE hdrshot_qt_diagnostics)
    target_compile_definitions(hdrshot_windows_capture_tests PRIVATE HDRSHOT_TEST_CAPTURE_LOG_SINK=1)
  endif()
  add_executable(hdrshot_windows_d3d_export_tests tests/windows_d3d_export_tests.cpp)
  target_link_libraries(hdrshot_windows_d3d_export_tests PRIVATE hdrshot_windows_d3d_export
      hdrshot_windows_capture hdrshot_ultra_hdr_codec ${HDRSHOT_ULTRAHDR_TARGET})
  target_include_directories(hdrshot_windows_d3d_export_tests SYSTEM PRIVATE
      "$<TARGET_PROPERTY:core,INCLUDE_DIRECTORIES>")
  target_include_directories(hdrshot_windows_d3d_export_tests PRIVATE tests)
  hdrshot_enable_warnings(hdrshot_windows_d3d_export_tests)
  add_test(NAME hdrshot_windows_d3d_export_tests COMMAND hdrshot_windows_d3d_export_tests)
  add_executable(hdrshot_windows_color_tests tests/windows_color_tests.cpp)
  target_link_libraries(hdrshot_windows_color_tests PRIVATE hdrshot_windows_color
      hdrshot_analysis_application hdrshot_analysis_cpu)
  target_include_directories(hdrshot_windows_color_tests PRIVATE tests)
  hdrshot_enable_warnings(hdrshot_windows_color_tests)
  add_test(NAME hdrshot_windows_color_tests COMMAND hdrshot_windows_color_tests)
endif()
