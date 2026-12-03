cmake_minimum_required(VERSION 3.29)

# c2y and the defer TS take clang 22, newer than the one Xcode ships.
if(APPLE AND NOT CMAKE_C_COMPILER AND NOT DEFINED ENV{CC})
  find_program(CMAKE_C_COMPILER clang
    PATHS /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin NO_DEFAULT_PATH)
endif()

project(cilent VERSION 0.0.0 LANGUAGES C)

# cmake knows no standard past C23, so the flags are given by hand.
set(CILENT_C2Y -std=c2y -fdefer-ts)
include(CheckCCompilerFlag)
check_c_compiler_flag(-fdefer-ts CILENT_HAS_DEFER)
if(NOT CILENT_HAS_DEFER)
  message(FATAL_ERROR
    "cilent is C2y with the defer TS, set CC to clang 22 or later")
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ${PROJECT_IS_TOP_LEVEL})

option(CILENT_BUILD_TESTS "build the cilent tests" ${PROJECT_IS_TOP_LEVEL})
option(CILENT_BINDINGS "generate the swift and kotlin bindings with ciffi" ON)
set(CILENT_OKHTTP_CLASSPATH "" CACHE STRING "okhttp and okio jars, needed to build the kotlin client jar")
option(CILENT_FETCH_OKHTTP "download pinned okhttp jars when CILENT_OKHTTP_CLASSPATH is empty" ${CILENT_BUILD_TESTS})

# the swift module needs swift enabled before ciffi_generate, consumers enable it first.
if(PROJECT_IS_TOP_LEVEL AND CILENT_BINDINGS)
  include(CheckLanguage)
  check_language(Swift)
  if(CMAKE_Swift_COMPILER)
    enable_language(Swift)
  endif()
endif()

add_library(cilent STATIC src/cilent.c src/reader.c)
add_library(cilent::cilent ALIAS cilent)
target_include_directories(cilent PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
set_target_properties(cilent PROPERTIES POSITION_INDEPENDENT_CODE ON)
# pread, open_memstream and strndup sit behind feature macros on glibc.
set(cilent_defines $<IF:$<PLATFORM_ID:Darwin>,_DARWIN_C_SOURCE,_GNU_SOURCE>)
target_compile_definitions(cilent PRIVATE ${cilent_defines})
target_compile_options(cilent PRIVATE ${CILENT_C2Y})
set(installed cilent)

find_package(CURL QUIET)
if(CURL_FOUND)
  add_library(cilent_curl STATIC src/curl.c)
  add_library(cilent::curl ALIAS cilent_curl)
  target_link_libraries(cilent_curl PUBLIC cilent PRIVATE CURL::libcurl)
  target_compile_definitions(cilent_curl PRIVATE ${cilent_defines})
  target_compile_options(cilent_curl PRIVATE ${CILENT_C2Y})
  set_target_properties(cilent_curl PROPERTIES POSITION_INDEPENDENT_CODE ON EXPORT_NAME curl)
  list(APPEND installed cilent_curl)
endif()

if(CILENT_BINDINGS)
  # a parent project may already provide ciffi, otherwise it is fetched,
  # from a checkout next to this one when there is.
  if(NOT COMMAND ciffi_generate)
    include(FetchContent)
    get_filename_component(local ${CMAKE_CURRENT_SOURCE_DIR}/../ciko-ciffi ABSOLUTE)
    if(NOT FETCHCONTENT_SOURCE_DIR_CIFFI AND EXISTS ${local}/CMakeLists.txt)
      set(FETCHCONTENT_SOURCE_DIR_CIFFI ${local})
    endif()
    FetchContent_Declare(ciffi GIT_REPOSITORY https://code.vexcited.com/ciko/ciffi.git GIT_TAG main)
    FetchContent_MakeAvailable(ciffi)
  endif()

  if(CILENT_FETCH_OKHTTP AND NOT CILENT_OKHTTP_CLASSPATH)
    # jvm builds fetch pinned okhttp jars from maven central, android apps get okhttp from gradle instead.
    set(maven https://repo1.maven.org/maven2)
    file(DOWNLOAD ${maven}/com/squareup/okhttp3/okhttp/4.12.0/okhttp-4.12.0.jar ${CMAKE_BINARY_DIR}/jars/okhttp-4.12.0.jar
      EXPECTED_HASH SHA256=b1050081b14bb7a3a7e55a4d3ef01b5dcfabc453b4573a4fc019767191d5f4e0)
    file(DOWNLOAD ${maven}/com/squareup/okio/okio-jvm/3.6.0/okio-jvm-3.6.0.jar ${CMAKE_BINARY_DIR}/jars/okio-jvm-3.6.0.jar
      EXPECTED_HASH SHA256=67543f0736fc422ae927ed0e504b98bc5e269fda0d3500579337cb713da28412)
    set(CILENT_OKHTTP_CLASSPATH ${CMAKE_BINARY_DIR}/jars/okhttp-4.12.0.jar ${CMAKE_BINARY_DIR}/jars/okio-jvm-3.6.0.jar
      CACHE STRING "" FORCE)
  endif()

  # without okhttp there is no kotlin client to default to, only the bindings are generated.
  set(kotlin KOTLIN_PACKAGE dev.ciko.cilent)
  if(CILENT_OKHTTP_CLASSPATH)
    list(APPEND kotlin KOTLIN_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/kotlin/CilentOkHttp.kt
      KOTLIN_CLASSPATH ${CILENT_OKHTTP_CLASSPATH} KOTLIN_DEFAULTS "cilent_client=CilentOkHttp()")
  endif()
  ciffi_generate(cilent
    HEADERS include/cilent/cilent.h
    NAMESPACE cilent
    SWIFT
    SWIFT_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/swift/CilentURLSession.swift
    SWIFT_DEFAULTS "cilent_client=CilentURLSession()"
    ${kotlin}
    NO_JNI)
endif()

# c consumers only need the headers and the static libraries, ciffi is not part of the install.
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
install(TARGETS ${installed} EXPORT cilent-targets)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT cilent-targets NAMESPACE cilent:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cilent)
configure_package_config_file(cmake/cilent-config.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/cilent-config.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cilent)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/cilent-config-version.cmake COMPATIBILITY SameMinorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/cilent-config.cmake ${CMAKE_CURRENT_BINARY_DIR}/cilent-config-version.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cilent)

if(CILENT_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
