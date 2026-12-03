cmake_minimum_required(VERSION 3.20)
# The mod's version, in one place: the DLL's version info (src/version.rc.in) and its log's first line
# (HW_VERSION in main.cpp) both take it. Four parts, as build.ps1 numbers builds: a dev build counts up the
# last one, and only a release commit takes a new version here.
project(BG3HorizontalWheel VERSION 1.1.0.0 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static runtime, so the DLL needs no Visual C++ redistributable beside the game.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

configure_file(src/version.rc.in ${CMAKE_CURRENT_BINARY_DIR}/version.rc @ONLY)
add_library(BG3HorizontalWheel SHARED src/main.cpp ${CMAKE_CURRENT_BINARY_DIR}/version.rc)
target_compile_options(BG3HorizontalWheel PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive->)
target_compile_definitions(BG3HorizontalWheel PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS
    HW_VERSION="${PROJECT_VERSION}")
