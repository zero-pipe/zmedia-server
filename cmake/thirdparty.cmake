# 内置三方库（libs/）路径探测与校验、OpenSSL 查找。
#
# 这些库以 in-tree 源码提交，必须存在，否则无法构建。本文件只做「校验 + 设置
# 路径变量 + 探测 OpenSSL」，不定义任何构建目标，保持顶层 CMakeLists 聚焦于
# 目标组织。include 后可用变量：
#   ZMS_KIT   —— libs/zmedia（媒体模型 kit 根目录）

set(ZMS_KIT "${CMAKE_CURRENT_SOURCE_DIR}/libs/zmedia" CACHE INTERNAL "zmedia kit root")

# 存在性校验：仓库把依赖源码直接提交在 libs/ 下，缺失即构建环境不完整。
if (NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libs/znet/CMakeLists.txt")
    message(FATAL_ERROR
        "Missing vendored source libs/znet.\n"
        "This repository commits its dependencies in-tree; restore that directory.")
endif ()
if (NOT EXISTS "${ZMS_KIT}/librtp/CMakeLists.txt")
    message(FATAL_ERROR
        "Missing vendored source libs/zmedia.\n"
        "This repository commits its dependencies in-tree; restore that directory.")
endif ()

# OpenSSL：未显式指定时在 Windows 上尝试常见安装位置（只检测 ssl.h）。
if (ZN_ENABLE_OPENSSL AND NOT OPENSSL_ROOT_DIR)
    if (WIN32 AND EXISTS "C:/Program Files/OpenSSL-Win64/include/openssl/ssl.h")
        set(OPENSSL_ROOT_DIR "C:/Program Files/OpenSSL-Win64" CACHE PATH "OpenSSL install prefix")
    endif ()
endif ()
