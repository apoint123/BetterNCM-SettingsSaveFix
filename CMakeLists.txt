cmake_minimum_required(VERSION 3.20)
project(BetterNCM-SettingsSaveFix LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 静态链接 MSVC 运行库（/MT / /MTd），避免插件加载依赖外部 VC++ 运行时 DLL
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_options("$<$<AND:$<CXX_COMPILER_ID:Clang>,$<NOT:$<CONFIG:Debug>>>:/clang:-Oz>")

add_library(detours STATIC
    third_party/detours/src/creatwth.cpp
    third_party/detours/src/detours.cpp
    third_party/detours/src/disasm.cpp
    third_party/detours/src/disolarm.cpp
    third_party/detours/src/disolarm64.cpp
    third_party/detours/src/disolia64.cpp
    third_party/detours/src/disolx64.cpp
    third_party/detours/src/disolx86.cpp
    third_party/detours/src/image.cpp
    third_party/detours/src/modules.cpp
)

target_include_directories(detours PUBLIC third_party/detours/src)
target_compile_definitions(detours PRIVATE
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0601
)
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    target_compile_options(detours PRIVATE -w)
else()
    target_compile_options(detours PRIVATE /W3)
endif()

add_library(settings_save_fix SHARED
    src/dllmain.cpp
    src/title_change_fix.cpp
    src/title_change_fix.h
    src/plugin.def
)

target_compile_features(settings_save_fix PRIVATE cxx_std_20)
target_include_directories(settings_save_fix PRIVATE
    src
    third_party/cef
    third_party/betterncm
)
target_link_libraries(settings_save_fix PRIVATE detours user32)
target_compile_definitions(settings_save_fix PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)
target_compile_options(settings_save_fix PRIVATE /W4 /utf-8)

# BetterNCM 原生插件的双架构命名约定：x86 为 <name>.dll，x64 为 <name>.dll.x64.dll
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set_target_properties(settings_save_fix PROPERTIES
        PREFIX ""
        OUTPUT_NAME "settings_save_fix.dll.x64"
    )
else()
    set_target_properties(settings_save_fix PROPERTIES
        PREFIX ""
        OUTPUT_NAME "settings_save_fix"
    )
endif()

# 将生成的编译数据库同步到源码根目录，供 clangd 从项目根目录加载
if(CMAKE_EXPORT_COMPILE_COMMANDS)
    add_custom_target(copy_compile_commands ALL
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_BINARY_DIR}/compile_commands.json"
                "${CMAKE_SOURCE_DIR}/compile_commands.json"
        COMMENT "同步 compile_commands.json 到源码根目录"
        VERBATIM
    )
endif()
