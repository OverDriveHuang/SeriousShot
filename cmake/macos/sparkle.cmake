# Only the native macOS GUI and its integration tests link Sparkle. The
# cross-platform catalog tool and Windows installer do not require this SDK.
set(HDRSHOT_SPARKLE_ARCHIVE "" CACHE FILEPATH "Local, unmodified Sparkle 2.11.1 tar.xz (optional)")
set(_sparkle_version "2.11.1")
set(_sparkle_sha "d1ab0b72bb04127d1bc3c530a65521a69399149c772d18937e4b5a18a73ade98")
set(_sparkle_sdk "${CMAKE_CURRENT_BINARY_DIR}/_deps/sparkle-${_sparkle_version}")
file(MAKE_DIRECTORY "${_sparkle_sdk}")
if(HDRSHOT_SPARKLE_ARCHIVE)
  set(_sparkle_archive "${HDRSHOT_SPARKLE_ARCHIVE}")
else()
  set(_sparkle_name "Sparkle-${_sparkle_version}.tar.xz")
  set(_sparkle_archive "${_sparkle_sdk}/${_sparkle_name}")
  file(DOWNLOAD
    "https://github.com/sparkle-project/Sparkle/releases/download/${_sparkle_version}/${_sparkle_name}"
    "${_sparkle_archive}" EXPECTED_HASH "SHA256=${_sparkle_sha}" TLS_VERIFY ON TIMEOUT 180)
endif()
file(SHA256 "${_sparkle_archive}" _sparkle_actual)
if(NOT _sparkle_actual STREQUAL _sparkle_sha)
  message(FATAL_ERROR "Sparkle archive SHA-256 mismatch. Use the official ${_sparkle_version} release.")
endif()
# Preserve the versioned framework's symlinks and executable permissions.
execute_process(COMMAND /usr/bin/tar -xf "${_sparkle_archive}" ./LICENSE ./Sparkle.framework
  WORKING_DIRECTORY "${_sparkle_sdk}" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND /usr/bin/codesign --verify --deep --strict "${_sparkle_sdk}/Sparkle.framework"
  COMMAND_ERROR_IS_FATAL ANY)

set(HDRSHOT_SPARKLE_PUBLIC_KEY "")
# Record the same build inputs as compiled_trust() for the signed bundle audit.
foreach(_name CHANNEL KEY_ID)
  string(REPLACE "&" "&amp;" _text "${HDRSHOT_UPDATE_${_name}}")
  string(REPLACE "<" "&lt;" _text "${_text}")
  string(REPLACE ">" "&gt;" HDRSHOT_SPARKLE_${_name} "${_text}")
endforeach()
set(HDRSHOT_SPARKLE_TESTING false)
if(HDRSHOT_UPDATE_TESTING)
  set(HDRSHOT_SPARKLE_TESTING true)
endif()
if(HDRSHOT_UPDATE_PUBLIC_KEY)
  string(LENGTH "${HDRSHOT_UPDATE_PUBLIC_KEY}" _sparkle_key_length)
  if(NOT _sparkle_key_length EQUAL 64 OR NOT HDRSHOT_UPDATE_PUBLIC_KEY MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "Expected a 32-byte Ed25519 update public key in lowercase hex")
  endif()
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  execute_process(COMMAND "${Python3_EXECUTABLE}" -c
    "import base64, sys; print(base64.b64encode(bytes.fromhex(sys.argv[1])).decode('ascii'))"
    "${HDRSHOT_UPDATE_PUBLIC_KEY}" OUTPUT_VARIABLE HDRSHOT_SPARKLE_PUBLIC_KEY
    OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
endif()

add_library(hdrshot_macos_sparkle STATIC
  src/platform/macos/update/macos_sparkle.mm
  src/platform/macos/update/macos_sparkle_bridge.cpp)
target_link_libraries(hdrshot_macos_sparkle PUBLIC hdrshot_qt_update
  "-framework AppKit" "-framework CFNetwork" "-framework Sparkle")
set_target_properties(hdrshot_macos_sparkle PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON)
target_compile_options(hdrshot_macos_sparkle PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
target_compile_options(hdrshot_macos_sparkle PUBLIC "-F${_sparkle_sdk}")
target_link_options(hdrshot_macos_sparkle INTERFACE "-F${_sparkle_sdk}")
hdrshot_enable_warnings(hdrshot_macos_sparkle)

function(hdrshot_embed_sparkle target)
  target_link_libraries(${target} PRIVATE hdrshot_macos_sparkle)
  set_property(TARGET ${target} APPEND PROPERTY BUILD_RPATH "@executable_path/../Frameworks")
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND /usr/bin/ditto "${_sparkle_sdk}/Sparkle.framework"
      "$<TARGET_BUNDLE_DIR:${target}>/Contents/Frameworks/Sparkle.framework"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_BUNDLE_DIR:${target}>/Contents/Resources/licenses"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_sparkle_sdk}/LICENSE"
      "$<TARGET_BUNDLE_DIR:${target}>/Contents/Resources/licenses/Sparkle-LICENSE.txt"
    VERBATIM)
endfunction()

if(BUILD_TESTING)
  add_executable(hdrshot_macos_sparkle_tests tests/update/macos_sparkle_tests.mm)
  target_link_libraries(hdrshot_macos_sparkle_tests PRIVATE hdrshot_macos_sparkle hdrshot_qt_settings)
  target_include_directories(hdrshot_macos_sparkle_tests PRIVATE tests)
  target_compile_options(hdrshot_macos_sparkle_tests PRIVATE -fobjc-arc)
  set_target_properties(hdrshot_macos_sparkle_tests PROPERTIES OBJCXX_STANDARD 20
    OBJCXX_STANDARD_REQUIRED ON BUILD_RPATH "${_sparkle_sdk}")
  add_test(NAME hdrshot_macos_sparkle_tests COMMAND hdrshot_macos_sparkle_tests)
  set_tests_properties(hdrshot_macos_sparkle_tests PROPERTIES TIMEOUT 45)
endif()
