cmake_minimum_required(VERSION 3.24)
project(epsilon VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(UNIX AND NOT APPLE AND (NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 14))
  message(FATAL_ERROR "Linux requires GCC 14 or newer for the C++23 standard library, including std::expected")
endif()

include(FetchContent)

FetchContent_Declare(
  nlohmann_json
  GIT_REPOSITORY https://github.com/nlohmann/json.git
  GIT_TAG v3.11.3
  GIT_SHALLOW TRUE
)

FetchContent_Declare(
  doctest
  GIT_REPOSITORY https://github.com/doctest/doctest.git
  GIT_TAG v2.4.11
  GIT_SHALLOW TRUE
)

FetchContent_Declare(
  ftxui
  GIT_REPOSITORY https://github.com/ArthurSonzogni/FTXUI.git
  GIT_TAG v5.0.0
  GIT_SHALLOW TRUE
)

FetchContent_Declare(
  cpp_mcp
  GIT_REPOSITORY https://github.com/hkr04/cpp-mcp.git
  GIT_TAG 4ab98975bd79c3ec86bd4f0b466b990b575a63f0
  GIT_SHALLOW TRUE
)

FetchContent_Declare(
  curl
  GIT_REPOSITORY https://github.com/curl/curl.git
  GIT_TAG curl-8_24_0
  GIT_SHALLOW TRUE
)

FetchContent_Declare(
  lua
  URL https://www.lua.org/ftp/lua-5.4.7.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

set(FTXUI_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)

set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(CURL_USE_OPENSSL ON CACHE BOOL "" FORCE)
set(CURL_USE_SCHANNEL OFF CACHE BOOL "" FORCE)
set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
set(CURL_ZSTD OFF CACHE BOOL "" FORCE)
set(CURL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)

set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
# Header-only httplib changes class layout under CPPHTTPLIB_OPENSSL_SUPPORT, so cpp_mcp and epsilon must agree.
set(MCP_SSL ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(nlohmann_json doctest ftxui cpp_mcp curl lua)

file(GLOB LUA_LIB_SOURCES CONFIGURE_DEPENDS "${lua_SOURCE_DIR}/src/*.c")
list(FILTER LUA_LIB_SOURCES EXCLUDE REGEX "/(lua|luac|onelua)\\.c$")
add_library(lua_lib STATIC ${LUA_LIB_SOURCES})
target_include_directories(lua_lib SYSTEM PUBLIC "${lua_SOURCE_DIR}/src")
if(UNIX)
  target_compile_definitions(lua_lib PRIVATE LUA_USE_POSIX LUA_USE_DLOPEN)
  target_link_libraries(lua_lib PUBLIC ${CMAKE_DL_LIBS} m)
endif()
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(lua_lib PRIVATE -w)
elseif(MSVC)
  target_compile_options(lua_lib PRIVATE /w)
endif()

option(EPSILON_LTO "Enable LTO on Release builds" ON)
set(EPSILON_LTO_MODE "FAT" CACHE STRING "LTO mode on Release builds (FAT or THIN)")
set_property(CACHE EPSILON_LTO_MODE PROPERTY STRINGS FAT THIN)

if(EPSILON_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT epsilon_ipo_supported OUTPUT epsilon_ipo_error)
  if(epsilon_ipo_supported)
    if(EPSILON_LTO_MODE STREQUAL "FAT" AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      # CMake defaults Clang/AppleClang IPO to -flto=thin; override to full (fat) LTO.
      set(CMAKE_CXX_COMPILE_OPTIONS_IPO "-flto=full")
    endif()
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
  else()
    message(WARNING "LTO requested but not supported by toolchain: ${epsilon_ipo_error}")
  endif()
endif()

find_package(OpenSSL 3.0.0 REQUIRED COMPONENTS SSL Crypto)
find_package(Threads REQUIRED)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  set(EPSILON_WARNING_FLAGS -Wall -Wextra -Wpedantic -Wno-unused-parameter)
elseif(MSVC)
  set(EPSILON_WARNING_FLAGS /W4)
endif()

add_library(epsilon_core STATIC
  src/cli/cli.cpp
  src/core/truncate.cpp
  src/core/tools.cpp
  src/core/http.cpp
  src/core/image.cpp
  src/core/auth.cpp
  src/core/models.cpp
  src/core/providers.cpp
  src/core/session.cpp
  src/core/compaction.cpp
  src/core/mcp.cpp
  src/core/acp.cpp
  src/core/clipboard.cpp
  src/core/extensibility.cpp
  src/core/lua_plugin.cpp
  src/core/plugins.cpp
  src/core/toml.cpp
  src/core/settings.cpp
  src/core/trust.cpp
  src/core/subagents.cpp
  src/core/agent.cpp
  src/core/commands.cpp
  src/modes/modes.cpp
  src/tui/render.cpp
  src/tui/tui.cpp
)

target_include_directories(epsilon_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_include_directories(epsilon_core SYSTEM PUBLIC
  ${cpp_mcp_SOURCE_DIR}/include
  ${cpp_mcp_SOURCE_DIR}/common
)
target_link_libraries(epsilon_core
  PUBLIC
    nlohmann_json::nlohmann_json
    ftxui::screen
    ftxui::dom
    ftxui::component
    CURL::libcurl
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
    mcp
)
target_link_libraries(epsilon_core PRIVATE lua_lib)

target_compile_definitions(epsilon_core PUBLIC CPPHTTPLIB_OPENSSL_SUPPORT)

if(APPLE)
  target_compile_definitions(epsilon_core PUBLIC EPSILON_MACOS=1)
elseif(UNIX)
  target_compile_definitions(epsilon_core PUBLIC EPSILON_LINUX=1)
endif()

target_compile_options(epsilon_core PRIVATE ${EPSILON_WARNING_FLAGS})

add_executable(ep src/main.cpp)
target_link_libraries(ep PRIVATE epsilon_core)
target_compile_options(ep PRIVATE ${EPSILON_WARNING_FLAGS})

enable_testing()
add_executable(epsilon_tests tests/test_main.cpp)
target_link_libraries(epsilon_tests PRIVATE epsilon_core doctest::doctest)
target_compile_options(epsilon_tests PRIVATE ${EPSILON_WARNING_FLAGS})

include(CTest)
add_test(NAME epsilon_unit_tests COMMAND epsilon_tests)
