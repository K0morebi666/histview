cmake_minimum_required(VERSION 3.20)

project(HistView VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

# SQLiteCpp builds SQLite as part of the dependency.
set(SQLITECPP_RUN_CPPLINT OFF CACHE BOOL "" FORCE)
set(SQLITECPP_RUN_CPPCHECK OFF CACHE BOOL "" FORCE)
set(SQLITECPP_INCLUDE_SCRIPT OFF CACHE BOOL "" FORCE)
set(SQLITECPP_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SQLITECPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SQLITECPP_USE_STATIC_RUNTIME OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    SQLiteCpp
    GIT_REPOSITORY https://github.com/SRombauts/SQLiteCpp.git
    GIT_TAG 3.3.1
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(SQLiteCpp)

FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.11.3
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(nlohmann_json)

find_package(OpenSSL QUIET)

add_executable(histview
    src/main.cpp
    src/browser_profile.cpp
    src/browser_profile.h
)

target_include_directories(histview PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(histview PRIVATE SQLiteCpp nlohmann_json::nlohmann_json)

if(OpenSSL_FOUND)
    message(STATUS "OpenSSL found: password decryption support enabled")
    target_compile_definitions(histview PRIVATE HAVE_OPENSSL=1)
    target_link_libraries(histview PRIVATE OpenSSL::Crypto)
else()
    message(STATUS "OpenSSL not found: optional password decryption support is disabled")
endif()

if(WIN32)
    target_link_libraries(histview PRIVATE shell32)
    if(MSVC)
        target_compile_options(histview PRIVATE /W4 /permissive- /utf-8)
        target_compile_definitions(histview PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
endif()

if(MSVC)
    set_property(TARGET histview PROPERTY VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endif()
