cmake_minimum_required(VERSION 3.21)
project(obs_archive CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)

find_package(FFMPEG REQUIRED)
find_package(Td CONFIG REQUIRED)

file(GLOB SOURCES src/*.cpp src/imgui/*.cpp)
foreach(name obs-archive obs-archive-test)
    add_executable(${name} WIN32 ${SOURCES} src/app.manifest)
    target_compile_options(${name} PRIVATE /utf-8)
    target_compile_definitions(${name} PRIVATE UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_include_directories(${name} PRIVATE ${FFMPEG_INCLUDE_DIRS})
    target_link_directories(${name} PRIVATE ${FFMPEG_LIBRARY_DIRS})
    target_link_libraries(${name} PRIVATE ${FFMPEG_LIBRARIES} Td::TdStatic d3d11 dxgi gdiplus)
endforeach()
# 测试版使用另一个端口（19351），不影响正在运行的正式版
target_compile_definitions(obs-archive-test PRIVATE TEST)
set_target_properties(obs-archive-test PROPERTIES EXCLUDE_FROM_ALL TRUE)
