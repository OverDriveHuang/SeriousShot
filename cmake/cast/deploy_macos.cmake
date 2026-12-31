# Invoked only for an opted-in developer build. Keep the FFmpeg SDK read-only
# and stage its exact dylib closure in a directory owned by this build.
cmake_minimum_required(VERSION 3.24)
set(cast_ffmpeg_manifest ffmpeg-development.json)

function(cast_install_name dylib result)
  execute_process(COMMAND /usr/bin/otool -D "${dylib}"
    OUTPUT_VARIABLE install_names COMMAND_ERROR_IS_FATAL ANY)
  string(REGEX MATCHALL "@rpath/[A-Za-z0-9_.+-]+[.]dylib" install_names "${install_names}")
  list(REMOVE_DUPLICATES install_names)
  list(LENGTH install_names count)
  if(NOT count EQUAL 1)
    message(FATAL_ERROR "Expected one relocatable install name for ${dylib}")
  endif()
  list(GET install_names 0 name)
  set(${result} "${name}" PARENT_SCOPE)
endfunction()

if(CMAKE_SCRIPT_MODE_FILE)
  get_filename_component(stage_parent "${CAST_STAGE}" DIRECTORY)
  if(NOT IS_ABSOLUTE "${CAST_STAGE}" OR
      NOT CAST_STAGE STREQUAL "${stage_parent}/SeriousShotCastFFmpeg" OR
      NOT CAST_STAMP STREQUAL "${stage_parent}/cast-ffmpeg.stamp")
    message(FATAL_ERROR "FFmpeg developer staging needs a build-owned destination")
  endif()
  file(REAL_PATH "${CAST_SDK}/lib" sdk_lib)
  cmake_path(IS_PREFIX sdk_lib "${CAST_STAGE}" NORMALIZE inside_sdk)
  if(inside_sdk OR NOT IS_DIRECTORY "${sdk_lib}" OR IS_SYMLINK "${CAST_STAGE}")
    message(FATAL_ERROR "Invalid FFmpeg developer staging destination or SDK")
  endif()

  foreach(component IN ITEMS avcodec avutil)
    cast_install_name("${sdk_lib}/lib${component}.dylib" entry)
    get_filename_component(name "${entry}" NAME)
    set(entry_${component} "${name}")
    list(APPEND remaining "${name}")
  endforeach()
  # An interrupted refresh must not leave a valid stamp over a partial stage.
  file(REMOVE "${CAST_STAMP}")
  file(REMOVE_RECURSE "${CAST_STAGE}")
  file(MAKE_DIRECTORY "${CAST_STAGE}")
  while(remaining)
    list(POP_FRONT remaining name)
    if(name IN_LIST staged)
      continue()
    endif()
    list(APPEND staged "${name}")
    file(REAL_PATH "${sdk_lib}/${name}" source)
    cmake_path(IS_PREFIX sdk_lib "${source}" NORMALIZE inside_sdk)
    if(NOT inside_sdk OR NOT EXISTS "${source}" OR IS_DIRECTORY "${source}")
      message(FATAL_ERROR "Missing or out-of-tree FFmpeg dependency ${name}")
    endif()
    cast_install_name("${source}" install_name)
    if(NOT install_name STREQUAL "@rpath/${name}")
      message(FATAL_ERROR "Unexpected FFmpeg install name ${install_name} for ${name}")
    endif()
    execute_process(COMMAND /usr/bin/lipo -verify_arch ${CAST_ARCHS} "${source}"
      COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND /usr/bin/otool -L "${source}"
      OUTPUT_VARIABLE linked COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND /usr/bin/otool -l "${source}"
      OUTPUT_VARIABLE load_commands COMMAND_ERROR_IS_FATAL ANY)

    string(REPLACE "\n" ";" linked "${linked}")
    set(edits "")
    foreach(line IN LISTS linked)
      string(STRIP "${line}" line)
      if(NOT line MATCHES "^(.+) [(]compatibility version ")
        continue()
      endif()
      set(dependency "${CMAKE_MATCH_1}")
      if(dependency STREQUAL install_name OR
          dependency MATCHES "^(/usr/lib/|/System/Library/Frameworks/)")
        continue()
      endif()
      if(NOT dependency MATCHES "^@(rpath|loader_path)/([A-Za-z0-9_.+-]+[.]dylib)$")
        message(FATAL_ERROR "Unsupported FFmpeg dependency ${dependency} in ${name}")
      endif()
      set(dependency_name "${CMAKE_MATCH_2}")
      list(APPEND remaining "${dependency_name}")
      if(NOT dependency STREQUAL "@loader_path/${dependency_name}")
        list(APPEND edits -change "${dependency}" "@loader_path/${dependency_name}")
      endif()
    endforeach()
    string(REGEX MATCHALL "cmd LC_RPATH\n[^\n]*\n +path [^\n]+" rpaths "${load_commands}")
    set(deleted "")
    foreach(rpath IN LISTS rpaths)
      if(rpath MATCHES "\n +path (.+) [(]offset [0-9]+[)]")
        set(path "${CMAKE_MATCH_1}")
        if(NOT path IN_LIST deleted)
          list(APPEND edits -delete_rpath "${path}")
          list(APPEND deleted "${path}")
        endif()
      endif()
    endforeach()

    file(COPY_FILE "${source}" "${CAST_STAGE}/${name}")
    if(edits)
      execute_process(COMMAND /usr/bin/install_name_tool ${edits} "${CAST_STAGE}/${name}"
        RESULT_VARIABLE edit_result ERROR_VARIABLE edit_message)
      if(NOT edit_result STREQUAL "0")
        message(FATAL_ERROR "Could not relocate ${name}: ${edit_message}")
      endif()
      # Relocation invalidates the pre-existing signature on the scratch copy.
      execute_process(COMMAND /usr/bin/codesign --force --sign - "${CAST_STAGE}/${name}"
        RESULT_VARIABLE sign_result ERROR_VARIABLE sign_message)
      if(NOT sign_result STREQUAL "0")
        message(FATAL_ERROR "Could not prepare development copy of ${name}: ${sign_message}")
      endif()
    endif()
    file(SHA256 "${CAST_STAGE}/${name}" hash)
    list(APPEND manifest_entries "    \"${name}\": \"${hash}\"")
  endwhile()
  list(SORT manifest_entries)
  list(JOIN manifest_entries ",\n" manifest_entries)
  file(WRITE "${CAST_STAGE}/${cast_ffmpeg_manifest}"
    "{\n  \"entry_points\": {\"avcodec\": \"${entry_avcodec}\", \"avutil\": \"${entry_avutil}\"},\n"
    "  \"sha256\": {\n${manifest_entries}\n  }\n}\n")
  file(SHA256 "${CAST_STAGE}/${cast_ffmpeg_manifest}" manifest_hash)
  file(WRITE "${CAST_STAMP}" "${manifest_hash}\n")
  return()
endif()

set(cast_ffmpeg_stage "${CMAKE_CURRENT_BINARY_DIR}/cast-dev/SeriousShotCastFFmpeg")
set(cast_ffmpeg_stamp "${CMAKE_CURRENT_BINARY_DIR}/cast-dev/cast-ffmpeg.stamp")
set(cast_ffmpeg_archs "${CMAKE_OSX_ARCHITECTURES}")
if(NOT cast_ffmpeg_archs)
  set(cast_ffmpeg_archs "${CMAKE_SYSTEM_PROCESSOR}")
endif()
# Watch the local SDK for rebuilds. The stage script resolves and copies just
# the dependencies of the two linked libav entry points.
file(GLOB cast_ffmpeg_inputs CONFIGURE_DEPENDS "${HDRSHOT_CAST_FFMPEG_ROOT}/lib/*.dylib")
add_custom_command(OUTPUT "${cast_ffmpeg_stamp}"
  BYPRODUCTS "${cast_ffmpeg_stage}/${cast_ffmpeg_manifest}"
  COMMAND "${CMAKE_COMMAND}" "-DCAST_SDK=${HDRSHOT_CAST_FFMPEG_ROOT}"
    "-DCAST_STAGE=${cast_ffmpeg_stage}" "-DCAST_STAMP=${cast_ffmpeg_stamp}"
    "-DCAST_ARCHS=${cast_ffmpeg_archs}" -P "${CMAKE_CURRENT_LIST_FILE}"
  DEPENDS "${CMAKE_CURRENT_LIST_FILE}" ${cast_ffmpeg_inputs}
  VERBATIM)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
# Make can consider the stamp current after individual byproducts disappear.
# Always check the staged files before a dependent target can copy them.
add_custom_target(hdrshot_cast_ffmpeg_runtime
  COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_LIST_DIR}/verify_runtime.py"
    "${cast_ffmpeg_stage}" --ffmpeg-stage "${cast_ffmpeg_stamp}"
  DEPENDS "${cast_ffmpeg_stamp}"
  VERBATIM)
