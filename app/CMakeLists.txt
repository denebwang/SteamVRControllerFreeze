cmake_minimum_required(VERSION 3.16)

add_executable(ControllerFreezeApp WIN32
    src/main.cpp
    src/ipc_client.cpp
    src/openvr_monitor.cpp
    src/dashboard_overlay.cpp
    src/settings.cpp
    src/main_window.cpp
    src/app.rc
)

target_include_directories(ControllerFreezeApp PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_definitions(ControllerFreezeApp PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
)

target_link_libraries(ControllerFreezeApp PRIVATE
    scf_common
    user32
    gdi32
    gdiplus
    d3d11
    shell32
    comctl32
    advapi32
)

if(MINGW)
    # UCRT 与静态链接选项由顶层 CMakeLists.txt 统一配置，此处仅保留 GUI Unicode 入口选项
    target_link_options(ControllerFreezeApp PRIVATE -municode)
elseif(MSVC)
    target_compile_options(ControllerFreezeApp PRIVATE /utf-8 /W4)
endif()

# 若仓库自带 openvr_api.dll，构建完成后自动复制到可执行文件同目录
set(SCF_OPENVR_DLL "${CMAKE_SOURCE_DIR}/third_party/openvr/win64/openvr_api.dll")
if(EXISTS "${SCF_OPENVR_DLL}")
    add_custom_command(TARGET ControllerFreezeApp POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${SCF_OPENVR_DLL}"
            "$<TARGET_FILE_DIR:ControllerFreezeApp>/openvr_api.dll"
        COMMENT "复制 openvr_api.dll 到 ControllerFreezeApp 输出目录"
    )
endif()
