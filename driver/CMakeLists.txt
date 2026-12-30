# SteamVR 控制器冻结服务端驱动（OpenVR Hook 驱动）
add_library(driver_controllerfreeze SHARED
    src/logger.cpp
    src/freeze_manager.cpp
    src/hooking.cpp
    src/ipc_server.cpp
    src/server_provider.cpp
    src/driver_entry.cpp
)

target_include_directories(driver_controllerfreeze
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_definitions(driver_controllerfreeze
    PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0601
)

target_link_libraries(driver_controllerfreeze
    PRIVATE
        scf_common
        minhook
)

# 驱动 DLL 命名严格为 driver_controllerfreeze.dll（移除 MinGW 默认 lib 前缀）
set_target_properties(driver_controllerfreeze PROPERTIES
    PREFIX ""
    OUTPUT_NAME "driver_controllerfreeze"
)

if(MINGW)
    # UCRT 与静态链接选项由顶层 CMakeLists.txt 统一配置
    target_compile_options(driver_controllerfreeze PRIVATE -Wall -Wextra -Wpedantic)
elseif(MSVC)
    target_compile_options(driver_controllerfreeze PRIVATE /utf-8 /W4)
endif()
