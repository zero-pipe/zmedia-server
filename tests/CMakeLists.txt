# ZMS automated tests. Enable with -DZMS_BUILD_TESTS=ON.
#
# 精简后的代表性单测：每个功能域保留 1-2 个守住关键契约/回归点的用例。
# Tests are plain C executables returning 0 on success, 1 on failure,
# registered with CTest. Keep them free of network ports and filesystem
# side effects unless a fixture directory is provided explicitly.

function(zms_add_test name)
    add_executable(${name} ${name}.c)
    target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(${name} PRIVATE zms znet zmedia_core)
    if(MSVC)
        target_compile_definitions(${name} PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
    add_test(NAME ${name} COMMAND ${name})
endfunction()

# 基础
zms_add_test(test_zbase)
# P0 冒烟：帧生命周期 / codec 注册 / 播放路径后缀
zms_add_test(test_core_smoke)
# 并发/生命周期契约
zms_add_test(test_poller_timer)
zms_add_test(test_gop_clear_race)
# 协议
zms_add_test(test_rtmp_handshake)
zms_add_test(test_http_parser)
zms_add_test(test_rtsp_range)
# 媒体格式往返
zms_add_test(test_zm_flv)
zms_add_test(test_zm_mpeg)
# 出流时间戳契约门禁（T-1..T-5）
zms_add_test(test_flv_live_timestamps)
# 配置模板与代码表一致性
zms_add_test(test_config_ini)
target_compile_definitions(test_config_ini PRIVATE
    ZMS_CONFIG_INI="${PROJECT_SOURCE_DIR}/conf/config.ini")

# 错误码风格门禁：zn_err_t 函数不得 return -1（-1 == ZN_ERR_NOMEM）。
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME check_errno_style
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/tests/check_errno_style.py
                     ${PROJECT_SOURCE_DIR}/src)
    # 并发模型契约门禁：poller 线程亲和 / 阻塞调用静态扫描。
    add_test(NAME check_poller_safety
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/tests/check_poller_safety.py
                     ${PROJECT_SOURCE_DIR}/src)
endif()

# 端到端冒烟：起真实服务 → 推流 → FLV/HLS/WebAPI。
# 仅在有 ffmpeg 时执行推流部分；无 ffmpeg 时该部分 SKIP（不判失败）。
# 需要本机端口可用，故打 integration 标签：本地用
#   ctest -L integration        单独跑
#   ctest -LE integration       跳过（CI 单元测试作业默认跳过）
if(ZN_BUILD_EXAMPLES AND Python3_Interpreter_FOUND)
    add_test(NAME smoke_e2e
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/tests/smoke_e2e.py)
    set_tests_properties(smoke_e2e PROPERTIES
        LABELS "integration"
        TIMEOUT 120)
endif()
