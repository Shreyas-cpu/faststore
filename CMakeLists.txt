cmake_minimum_required(VERSION 3.16)
project(faststore VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Sanitizers: -DFASTSTORE_SANITIZE=address;undefined  or  =thread
set(FASTSTORE_SANITIZE "" CACHE STRING "Sanitizers to enable (address;undefined or thread)")
option(FASTSTORE_BUILD_TESTS "Build the tests" ON)

add_compile_options(-Wall -Wextra -Wpedantic -Werror)
if(FASTSTORE_SANITIZE)
  string(REPLACE ";" "," _san "${FASTSTORE_SANITIZE}")
  add_compile_options(-fsanitize=${_san} -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=${_san})
endif()

find_package(Threads REQUIRED)

add_library(faststore_core STATIC
  src/AccessLog.cpp
  src/Config.cpp
  src/HttpParser.cpp
  src/FileStore.cpp
  src/ThreadPool.cpp
  src/Connection.cpp
  src/EventLoop.cpp)
target_include_directories(faststore_core PUBLIC include)
target_link_libraries(faststore_core PUBLIC Threads::Threads)

add_executable(faststore src/main.cpp)
target_link_libraries(faststore PRIVATE faststore_core)

if(FASTSTORE_BUILD_TESTS)
  enable_testing()
  find_package(GTest REQUIRED)
  include(GoogleTest)
  add_executable(unit_tests
    tests/HttpParserTest.cpp
    tests/FileStoreTest.cpp
    tests/ThreadPoolTest.cpp)
  target_link_libraries(unit_tests PRIVATE faststore_core GTest::gtest_main)
  gtest_discover_tests(unit_tests)

  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_test(NAME integration
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration_test.py $<TARGET_FILE:faststore>)
  add_test(NAME regression
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/regression_test.py $<TARGET_FILE:faststore>)
  set_tests_properties(integration regression PROPERTIES TIMEOUT 180)
endif()
