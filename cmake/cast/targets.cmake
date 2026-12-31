option(HDRSHOT_CAST_MOONLIGHT "Enable the HEVC and Opus cast backend" OFF)
option(HDRSHOT_PRIVATE_CAST_CANDIDATE "Include the pinned cast backend in a private release candidate" OFF)
option(HDRSHOT_PUBLIC_CAST_RELEASE "Include the pinned cast backend in a public stable release" OFF)
if(HDRSHOT_PRIVATE_CAST_CANDIDATE AND HDRSHOT_PUBLIC_CAST_RELEASE)
  message(FATAL_ERROR "Select either a private cast candidate or a public cast release")
endif()
if(HDRSHOT_PRIVATE_CAST_CANDIDATE OR HDRSHOT_PUBLIC_CAST_RELEASE)
  if(NOT HDRSHOT_CAST_MOONLIGHT OR NOT HDRSHOT_RELEASE_BUILD OR
     NOT EXISTS "${PROJECT_SOURCE_DIR}/.seriousshot-export.json" OR
     HDRSHOT_UPDATE_TESTING OR NOT HDRSHOT_UPDATE_CHANNEL STREQUAL "stable" OR
     NOT HDRSHOT_UPDATE_PUBLIC_KEY OR NOT HDRSHOT_UPDATE_KEY_ID)
    message(FATAL_ERROR "Cast releases require an exported release tree and stable update identity")
  endif()
elseif(HDRSHOT_CAST_MOONLIGHT AND HDRSHOT_RELEASE_BUILD)
  message(FATAL_ERROR "Select HDRSHOT_PUBLIC_CAST_RELEASE or HDRSHOT_PRIVATE_CAST_CANDIDATE for a release with casting")
endif()
if(HDRSHOT_CAST_MOONLIGHT)
  include("${CMAKE_CURRENT_LIST_DIR}/moon.cmake")
  if(APPLE)
    include("${CMAKE_CURRENT_LIST_DIR}/mac_ffmpeg.cmake")
    include("${CMAKE_CURRENT_LIST_DIR}/deploy_macos.cmake")
  endif()
  if(BUILD_TESTING)
    add_subdirectory(tests/cast/moon)
  endif()
endif()

if(APPLE)
  add_library(hdrshot_cast_native STATIC
    src/platform/macos/macos_cast_player.mm src/platform/macos/macos_cast_network.cpp)
  target_include_directories(hdrshot_cast_native PUBLIC src)
  target_link_libraries(hdrshot_cast_native PUBLIC Qt6::Widgets "-framework AVFoundation"
    "-framework CoreMedia" "-framework CoreVideo" "-framework VideoToolbox"
    "-framework Metal" "-framework QuartzCore" "-framework AppKit" "-framework IOKit")
  set_target_properties(hdrshot_cast_native PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON)
  target_compile_options(hdrshot_cast_native PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
  if(HDRSHOT_CAST_MOONLIGHT)
    target_link_libraries(hdrshot_cast_native PRIVATE hdrshot_cast_mac_ffmpeg)
    if(BUILD_TESTING)
      hdrshot_add_macos_cast_ffmpeg_tests()
    endif()
  endif()
  set(HDRSHOT_CAST_RUNTIME "${PROJECT_SOURCE_DIR}/.build-tools/cast-runtime" CACHE PATH
      "Relocatable CPython + aioquic from cmake/cast/mac_runtime.py")
  function(hdrshot_copy_cast target dest)
    if(EXISTS "${HDRSHOT_CAST_RUNTIME}/bin/python3.14")
      if(NOT EXISTS "${HDRSHOT_CAST_RUNTIME}/unsigned-runtime.json")
        message(FATAL_ERROR "Stale cast runtime. Use bash scripts/build_macos_cast_runtime.sh to prepare a clean runtime.")
      endif()
      set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS
        "${HDRSHOT_CAST_RUNTIME}/unsigned-runtime.json")
      add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different "${HDRSHOT_CAST_RUNTIME}" "${dest}"
        VERBATIM)
    elseif(HDRSHOT_CAST_MOONLIGHT)
      message(FATAL_ERROR "HDRSHOT_CAST_MOONLIGHT requires the prepared cast runtime")
    else()
      message(WARNING "Missing cast runtime: run bash scripts/build_macos_cast_runtime.sh and reconfigure")
    endif()
    set(worker "${PROJECT_SOURCE_DIR}/src/cast/worker.py")
    set(frameworks "${dest}/../../Frameworks")
    if(HDRSHOT_CAST_MOONLIGHT)
      list(APPEND worker "${PROJECT_SOURCE_DIR}/src/cast/ssm_transport.py")
      add_dependencies(${target} hdrshot_cast_moon hdrshot_cast_ffmpeg_runtime)
      set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS
        "$<TARGET_FILE:hdrshot_cast_moon>" "${cast_ffmpeg_stamp}")
      set_property(TARGET ${target} APPEND PROPERTY BUILD_RPATH
        "@executable_path/../Frameworks/SeriousShotCastFFmpeg")
      add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${dest}" "${frameworks}"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${frameworks}/SeriousShotCastFFmpeg"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${cast_ffmpeg_stage}"
            "${frameworks}/SeriousShotCastFFmpeg"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:hdrshot_cast_moon>"
            "${frameworks}/libhdrshot_cast_moon.dylib" VERBATIM)
    else()
      add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E rm -f "${dest}/ssm_transport.py"
            "${frameworks}/libhdrshot_cast_moon.dylib"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${frameworks}/SeriousShotCastFFmpeg" VERBATIM)
    endif()
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${worker}")
    add_custom_command(TARGET ${target} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${dest}"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${worker} "${dest}" VERBATIM)
  endfunction()
  function(hdrshot_embed_cast target)
    hdrshot_copy_cast(${target} "$<TARGET_BUNDLE_DIR:${target}>/Contents/Resources/cast")
  endfunction()
elseif(WIN32)
  include(cmake/windows_cast.cmake)
endif()

# The standalone Windows pipe test also queries LAN bindings via cast_native.
target_sources(hdrshot_cast_native PRIVATE src/platform/qt/cast_lan.cpp)
target_link_libraries(hdrshot_cast_native PRIVATE Qt6::Network)
if(APPLE)
  target_link_libraries(hdrshot_cast_native PRIVATE "-framework SystemConfiguration" "-framework CoreFoundation")
endif()

add_library(hdrshot_cast_transport STATIC
  src/platform/qt/cast_transport.cpp src/platform/qt/cast_trace_session.cpp)
target_link_libraries(hdrshot_cast_transport PUBLIC hdrshot_ports Qt6::Network hdrshot_cast_native)
if(HDRSHOT_CAST_MOONLIGHT)
  target_compile_definitions(hdrshot_cast_transport PRIVATE HDRSHOT_CAST_MOONLIGHT=1)
endif()
if(WIN32)
  target_link_libraries(hdrshot_cast_transport PRIVATE iphlpapi ws2_32)
endif()
target_include_directories(hdrshot_cast_transport PUBLIC src)
target_link_libraries(hdrshot_qt_overlay_ui PUBLIC hdrshot_cast_transport)
target_sources(hdrshot_qt_settings PRIVATE
  src/ui/qt/cast_join.cpp src/ui/qt/cast_viewer.cpp src/platform/qt/cast_receiver.cpp)
target_link_libraries(hdrshot_qt_settings PUBLIC hdrshot_cast_transport)
if(BUILD_TESTING)
  find_package(Qt6 REQUIRED COMPONENTS Test)
  add_executable(hdrshot_cast_transport_tests tests/cast_transport_tests.cpp)
  target_include_directories(hdrshot_cast_transport_tests PRIVATE tests)
  target_link_libraries(hdrshot_cast_transport_tests PRIVATE hdrshot_cast_transport)
  add_test(NAME hdrshot_cast_transport_tests COMMAND hdrshot_cast_transport_tests)
  add_executable(hdrshot_cast_trace_tests tests/cast_trace_tests.cpp)
  target_include_directories(hdrshot_cast_trace_tests PRIVATE tests)
  target_link_libraries(hdrshot_cast_trace_tests PRIVATE hdrshot_cast_transport hdrshot_qt_diagnostics)
  hdrshot_enable_warnings(hdrshot_cast_trace_tests)
  add_test(NAME hdrshot_cast_trace_tests COMMAND hdrshot_cast_trace_tests)
  add_executable(hdrshot_cast_ui_tests tests/cast_ui_tests.cpp)
  target_include_directories(hdrshot_cast_ui_tests PRIVATE tests)
  target_link_libraries(hdrshot_cast_ui_tests PRIVATE hdrshot_qt_settings Qt6::Test)
  add_test(NAME hdrshot_cast_ui_tests COMMAND hdrshot_cast_ui_tests)
  set_tests_properties(hdrshot_cast_ui_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
  # The default 800px virtual screen shrinks below the viewer minimum at 2x.
  file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/cast-screen.json" CONTENT
    [=[{"screens":[{"width":2560,"height":1440}]}]=])
  add_test(NAME hdrshot_cast_ui_scaled_tests COMMAND hdrshot_cast_ui_tests)
  add_test(NAME hdrshot_cast_ui_retina_tests COMMAND hdrshot_cast_ui_tests)
  set_tests_properties(hdrshot_cast_ui_scaled_tests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen:configfile=cast-screen.json;QT_SCALE_FACTOR=1.5")
  set_tests_properties(hdrshot_cast_ui_retina_tests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen:configfile=cast-screen.json;QT_SCALE_FACTOR=2")
endif()
target_sources(hdrshot_qt_overlay_ui PRIVATE src/ui/qt/cast_host.cpp)
if(BUILD_TESTING AND APPLE)
  add_executable(hdrshot_macos_cast_tests tests/macos_cast_tests.mm)
  target_include_directories(hdrshot_macos_cast_tests PRIVATE tests)
  target_link_libraries(hdrshot_macos_cast_tests PRIVATE hdrshot_macos_recording Qt6::Widgets "-framework QuartzCore")
  if(HDRSHOT_CAST_MOONLIGHT)
    target_link_libraries(hdrshot_macos_cast_tests PRIVATE hdrshot_cast_mac_ffmpeg)
  endif()
  target_compile_options(hdrshot_macos_cast_tests PRIVATE -fobjc-arc)
  set_target_properties(hdrshot_macos_cast_tests PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON)
  add_test(NAME hdrshot_macos_cast_tests COMMAND hdrshot_macos_cast_tests)
endif()

if(BUILD_TESTING AND APPLE)
  # Isolate native decoder pressure and recording/casting cadence with synthetic input.
  add_executable(hdrshot_macos_cast_pressure EXCLUDE_FROM_ALL tests/macos_cast_pressure.mm)
  target_compile_options(hdrshot_macos_cast_pressure PRIVATE -fobjc-arc)
  target_link_libraries(hdrshot_macos_cast_pressure PRIVATE hdrshot_macos_recording Qt6::Widgets "-framework QuartzCore")
  if(HDRSHOT_CAST_MOONLIGHT)
    target_link_libraries(hdrshot_macos_cast_pressure PRIVATE hdrshot_cast_mac_ffmpeg)
  endif()
  set_target_properties(hdrshot_macos_cast_pressure PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON)
  add_executable(hdrshot_macos_cast_pacing EXCLUDE_FROM_ALL tests/macos_cast_pacing.mm)
  target_compile_options(hdrshot_macos_cast_pacing PRIVATE -fobjc-arc)
  target_link_libraries(hdrshot_macos_cast_pacing PRIVATE hdrshot_macos_recording)
  set_target_properties(hdrshot_macos_cast_pacing PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON)
  add_executable(hdrshot_macos_cast_live EXCLUDE_FROM_ALL tests/macos_cast_live.mm)
  target_compile_options(hdrshot_macos_cast_live PRIVATE -fobjc-arc)
  target_link_libraries(hdrshot_macos_cast_live PRIVATE
    hdrshot_macos_recording hdrshot_qt_overlay_ui hdrshot_cast_native)
  set_target_properties(hdrshot_macos_cast_live PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/CastTest/MacOS")
  hdrshot_copy_cast(hdrshot_macos_cast_live "${CMAKE_BINARY_DIR}/CastTest/Resources/cast")
  # Opt-in only. The native viewer is never opened by routine CTest.
  add_executable(hdrshot_macos_cast_view EXCLUDE_FROM_ALL tests/macos_cast_view.mm)
  target_compile_options(hdrshot_macos_cast_view PRIVATE -fobjc-arc)
  target_link_libraries(hdrshot_macos_cast_view PRIVATE hdrshot_qt_settings hdrshot_cast_transport)
  set_target_properties(hdrshot_macos_cast_view PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/CastViewTest/MacOS")
  hdrshot_copy_cast(hdrshot_macos_cast_view "${CMAKE_BINARY_DIR}/CastViewTest/Resources/cast")
  if(EXISTS "${HDRSHOT_CAST_RUNTIME}/unsigned-runtime.json")
    # A host-free target exercises the same POST_BUILD layout as the application.
    set(cast_fixture "${CMAKE_CURRENT_BINARY_DIR}/CastRuntimeTest/$<CONFIG>/Contents")
    set(cast_runtime_test_options "")
    if(HDRSHOT_CAST_MOONLIGHT)
      add_executable(hdrshot_cast_runtime_fixture tests/cast/macos_ffmpeg_runtime_probe.cpp)
      target_link_libraries(hdrshot_cast_runtime_fixture PRIVATE hdrshot_cast_mac_ffmpeg_sdk)
      set_target_properties(hdrshot_cast_runtime_fixture PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "@executable_path/../Frameworks/SeriousShotCastFFmpeg"
        INSTALL_RPATH_USE_LINK_PATH FALSE)
      list(APPEND cast_runtime_test_options --moonlight --cmake "${CMAKE_COMMAND}"
        --probe "$<TARGET_FILE_NAME:hdrshot_cast_runtime_fixture>")
    else()
      set(cast_fixture_source "${CMAKE_CURRENT_BINARY_DIR}/cast-runtime-fixture.cpp")
      file(GENERATE OUTPUT "${cast_fixture_source}" CONTENT "int main() { return 0; }\n")
      add_executable(hdrshot_cast_runtime_fixture "${cast_fixture_source}")
    endif()
    set_target_properties(hdrshot_cast_runtime_fixture PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${cast_fixture}/MacOS")
    hdrshot_copy_cast(hdrshot_cast_runtime_fixture "${cast_fixture}/Resources/cast")
    add_test(NAME hdrshot_cast_runtime_layout_tests COMMAND "${Python3_EXECUTABLE}" -B
      "${PROJECT_SOURCE_DIR}/tests/cast/test_moon_runtime.py" "${cast_fixture}/Resources/cast"
      --compiler "${CMAKE_CXX_COMPILER}" ${cast_runtime_test_options})
    set_tests_properties(hdrshot_cast_runtime_layout_tests PROPERTIES TIMEOUT 120)
    set(cast_worker_environment
      "PYTHONPATH=${HDRSHOT_CAST_RUNTIME}/packages"
      "OPENSSL_CONF=${HDRSHOT_CAST_RUNTIME}/ssl/openssl.cnf"
      "PYTHONNOUSERSITE=1" --unset=PYTHONHOME)
    add_test(NAME hdrshot_cast_worker_tests COMMAND ${CMAKE_COMMAND} -E env
      ${cast_worker_environment}
      "${HDRSHOT_CAST_RUNTIME}/bin/python3.14" -s -B "${PROJECT_SOURCE_DIR}/tests/cast/test_worker.py")
    # Includes real-time control and media deadline tests on both protocols.
    set_tests_properties(hdrshot_cast_worker_tests PROPERTIES TIMEOUT 240)
    if(HDRSHOT_CAST_MOONLIGHT)
      add_test(NAME hdrshot_cast_ssm_transport_tests COMMAND ${CMAKE_COMMAND} -E env
        ${cast_worker_environment} --unset=HDRSHOT_SSM_TEST_REAL_AUS
        "HDRSHOT_SSM_TEST_LIBRARY=$<TARGET_FILE:hdrshot_cast_moon>"
        "${HDRSHOT_CAST_RUNTIME}/bin/python3.14" -s -B
        "${PROJECT_SOURCE_DIR}/tests/cast/test_ssm_transport.py")
      set_tests_properties(hdrshot_cast_ssm_transport_tests PROPERTIES TIMEOUT 240)
    endif()
  endif()
endif()
