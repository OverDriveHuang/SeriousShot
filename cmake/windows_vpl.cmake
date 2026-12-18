# Build only Intel's API and dispatcher. The GPU runtime comes from the driver.
# The upstream root also configures CPack, examples and global build settings.
function(hdrshot_add_windows_vpl)
  set(BUILD_SHARED_LIBS OFF)
  set(BUILD_TESTS OFF)
  set(INSTALL_DEV OFF)
  set(INSTALL_LIB OFF)
  set(CMAKE_CXX_STANDARD 17)
  FetchContent_Declare(intel_vpl
      URL https://codeload.github.com/intel/libvpl/tar.gz/refs/tags/v2.17.0
      URL_HASH SHA256=4de3e2faf1e8307fb282e4a43f443191810f6a6b0a484fffa7995ba1c814c6ec
      DOWNLOAD_EXTRACT_TIMESTAMP FALSE
      SOURCE_SUBDIR api)
  FetchContent_MakeAvailable(intel_vpl)
  get_target_property(vpl_headers vpl-api INTERFACE_INCLUDE_DIRECTORIES)
  if(NOT vpl_headers STREQUAL "${intel_vpl_SOURCE_DIR}/api")
    message(FATAL_ERROR "Intel VPL needs its matching headers. Check ONEVPL_API_HEADER_DIRECTORY.")
  endif()
  set_property(TARGET vpl-api PROPERTY INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${vpl_headers}")
  add_subdirectory("${intel_vpl_SOURCE_DIR}/libvpl" "${intel_vpl_BINARY_DIR}/dispatcher" EXCLUDE_FROM_ALL)
  # 2.17.0's low-latency path tests implementation zero for its API version,
  # even when DXGIAdapterIndex selects a different GPU for the real session.
  # Apply the same selection to the probe. Keep the upstream tree intact and
  # retain the driver's restricted lookup instead of scanning PATH for DLLs.
  set(probe "${intel_vpl_SOURCE_DIR}/libvpl/src/mfx_dispatcher_vpl_lowlatency.cpp")
  file(SHA256 "${probe}" digest)
  if(NOT digest STREQUAL "003434a5d239f330ed9a071103af576923ae664fb098086e999df93cd37c9561")
    message(FATAL_ERROR "Review the oneVPL adapter probe before changing dispatcher versions")
  endif()
  file(READ "${probe}" original)
  string(REPLACE "vplParam.VendorImplID = adapterID;"
      "vplParam.VendorImplID = (libInfo->libType == LibTypeVPL && m_specialConfig.bIsSet_dxgiAdapterIdx)
                                   ? m_specialConfig.dxgiAdapterIdx : adapterID;"
      patched "${original}")
  if(patched STREQUAL original)
    message(FATAL_ERROR "oneVPL adapter probe not found")
  endif()
  set(generated "${intel_vpl_BINARY_DIR}/dispatcher/display_adapter_probe.cpp")
  file(CONFIGURE OUTPUT "${generated}" CONTENT "@patched@" @ONLY)
  set_source_files_properties("${probe}" TARGET_DIRECTORY VPL PROPERTIES HEADER_FILE_ONLY ON)
  target_sources(VPL PRIVATE "${generated}")
  if(MSVC)
    target_compile_options(VPL PRIVATE /GS /guard:cf)
  endif()
endfunction()

hdrshot_add_windows_vpl()
