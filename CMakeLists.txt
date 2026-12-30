cmake_minimum_required(VERSION 3.16)

project(SteamVRControllerFreeze LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "SteamVRControllerFreeze 仅支持 64 位 (x64) Windows 目标。")
endif()

# 编译选项与运行库配置
if(MSVC)
    add_compile_options(/utf-8 /W4)
elseif(MINGW)
    # CLion 捆绑的 MinGW-w64 (GCC 15.2) 中 libwinpthread.a 基于 UCRT 构建，
    # 统一使用 -mcrtdll=ucrt 编译与链接到 Windows 内置 UCRT 运行时，并静态链接运行时，
    # 确保全部目标一致干净、无外部 MinGW DLL 依赖。
    add_compile_options(-Wall -Wextra -mcrtdll=ucrt)
    add_link_options(-static -static-libgcc -static-libstdc++ -mcrtdll=ucrt)
endif()

# 公共头文件路径接口目标（供驱动、控制端和测试共用）
add_library(scf_common INTERFACE)
target_include_directories(scf_common INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/common"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/openvr/headers"
)

# MinHook 静态库目标（x64）
add_library(minhook STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook/src/buffer.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook/src/hook.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook/src/trampoline.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook/src/hde/hde64.c"
)
target_include_directories(minhook
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook/src/hde"
)
if(MINGW)
    target_compile_options(minhook PRIVATE -w)
elseif(MSVC)
    target_compile_options(minhook PRIVATE /w)
endif()

# 子工程（按需启用，方便在骨架初始化阶段直接验证顶层配置）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/driver/CMakeLists.txt")
    add_subdirectory(driver)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/app/CMakeLists.txt")
    add_subdirectory(app)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    enable_testing()
    add_subdirectory(tests)
endif()
