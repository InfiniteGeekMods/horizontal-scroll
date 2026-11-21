cmake_minimum_required(VERSION 3.20)
project(BG3HorizontalWheel CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static runtime, so the DLL needs no Visual C++ redistributable beside the game.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(BG3HorizontalWheel SHARED src/main.cpp)
target_compile_options(BG3HorizontalWheel PRIVATE /W4 /permissive-)
target_compile_definitions(BG3HorizontalWheel PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
