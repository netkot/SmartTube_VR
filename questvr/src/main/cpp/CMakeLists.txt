cmake_minimum_required(VERSION 3.22.1)
project(questvr CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(OpenXR REQUIRED CONFIG)

add_library(questvr SHARED questvr.cpp)

target_compile_definitions(questvr PRIVATE XR_USE_PLATFORM_ANDROID XR_USE_GRAPHICS_API_OPENGL_ES)
target_compile_options(questvr PRIVATE -Wall -Wno-unused-parameter)

target_link_libraries(questvr
        OpenXR::openxr_loader
        EGL
        GLESv3
        android
        log)
