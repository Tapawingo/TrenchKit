cmake_minimum_required(VERSION 3.24)

include(cmake/version.cmake)

# vcpkg's DLL copying races with the Qt deploy steps under parallel links; its libraries are static here anyway.
set(VCPKG_APPLOCAL_DEPS OFF)
# Static libraries with the shared CRT that Qt needs; the default Windows triplet builds DLLs.
if(CMAKE_HOST_WIN32)
  set(VCPKG_TARGET_TRIPLET x64-windows-static-md CACHE STRING "")
  set(VCPKG_HOST_TRIPLET x64-windows-static-md CACHE STRING "")
endif()

project(TrenchKit
  VERSION ${TRENCHKIT_VERSION_MAJOR}.${TRENCHKIT_VERSION_MINOR}.${TRENCHKIT_VERSION_PATCH}
  LANGUAGES CXX
)

if(TRENCHKIT_VERSION_PRERELEASE)
    set(TRENCHKIT_FULL_VERSION "${PROJECT_VERSION}-${TRENCHKIT_VERSION_PRERELEASE}")
else()
    set(TRENCHKIT_FULL_VERSION "${PROJECT_VERSION}")
endif()

enable_testing()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Sanitizer build types
set(CMAKE_CXX_FLAGS_ASAN
    "-g -O1 -fsanitize=address -fno-omit-frame-pointer"
    CACHE STRING "Flags for ASan build" FORCE
)
set(CMAKE_CXX_FLAGS_UBSAN
    "-g -O1 -fsanitize=undefined -fno-omit-frame-pointer"
    CACHE STRING "Flags for UBSan build" FORCE
)
set(CMAKE_CXX_FLAGS_TSAN
    "-g -O1 -fsanitize=thread -fno-omit-frame-pointer"
    CACHE STRING "Flags for TSan build" FORCE
)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

# WebEngineWidgets (Chromium) powers the in-app browser; MinGW kits do not ship it, so build with MSVC or gcc.
# WebChannel/Positioning are WebEngineWidgets' own dependencies; listed explicitly for a clear error
# if a Qt kit is missing them, rather than a cryptic failure deep inside WebEngineWidgets' own config.
find_package(Qt6 6.5 REQUIRED COMPONENTS
  Widgets Network Concurrent Test WebSockets WebEngineWidgets WebChannel Positioning LinguistTools)

find_package(zip CONFIG REQUIRED)
find_package(LibArchive REQUIRED)

qt_standard_project_setup()

add_subdirectory(updater)
add_subdirectory(src)
add_subdirectory(tests)
