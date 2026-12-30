# SteamVR 控制器冻结驱动端到端 Mock 集成测试

add_executable(mock_vrserver_test
    mock_vrserver_test.cpp
)

target_link_libraries(mock_vrserver_test
    PRIVATE
        scf_common
)

if(MINGW)
    # UCRT 与静态链接选项由顶层 CMakeLists.txt 统一配置
    target_compile_options(mock_vrserver_test PRIVATE -Wall -Wextra -Wpedantic)
elseif(MSVC)
    target_compile_options(mock_vrserver_test PRIVATE /utf-8 /W4)
endif()

if(TARGET driver_controllerfreeze)
    add_dependencies(mock_vrserver_test driver_controllerfreeze)
    add_test(
        NAME mock_vrserver_test
        COMMAND mock_vrserver_test "$<TARGET_FILE:driver_controllerfreeze>"
    )
endif()
