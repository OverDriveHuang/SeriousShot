cmake_minimum_required(VERSION 3.24)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(SeriousShotMoonTests LANGUAGES C)
  include(CTest)
  include("${CMAKE_CURRENT_LIST_DIR}/../../../cmake/cast/moon.cmake")
endif()

if(BUILD_TESTING)
  add_executable(hdrshot_cast_moon_tests ssm_tests.c)
  target_link_libraries(hdrshot_cast_moon_tests PRIVATE hdrshot_cast_moon)
  target_compile_features(hdrshot_cast_moon_tests PRIVATE c_std_11)
  add_test(NAME hdrshot_cast_moon_tests COMMAND hdrshot_cast_moon_tests)
endif()
