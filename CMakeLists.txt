cmake_minimum_required(VERSION 3.21)
project(SilentLens LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(silentlens
    src/main.cpp
    src/util.cpp
    src/window.cpp
    src/capture.cpp
    src/ocr.cpp
    src/profile.cpp
    src/overlay.cpp
)

target_include_directories(silentlens PRIVATE src)

target_compile_options(silentlens PRIVATE
    /W4
    /permissive-
    /EHsc
    /await:strict
)

target_compile_definitions(silentlens PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    WINRT_LEAN_AND_MEAN
)

target_link_libraries(silentlens PRIVATE
    d3d11.lib
    dxgi.lib
    gdiplus.lib
    windowsapp.lib
)

set_target_properties(silentlens PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    VS_GLOBAL_CppWinRTOptimized true
    VS_GLOBAL_CppWinRTRootNamespaceAutoMerge true
    VS_GLOBAL_CppWinRTGenerateWindowsMetadata true
)
