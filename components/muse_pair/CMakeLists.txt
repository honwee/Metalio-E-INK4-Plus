# muse_pair：Muse Gadget 蓝牙配对（Muse Link setup v5）在 ESP-IDF / NimBLE 上的宿主胶水。
# 协议核心是 components/mg_link_setup（muse-gadget-sdk，Apache-2.0，原样 vendoring）。
# SPDX-License-Identifier: Apache-2.0
#
# src/muse_pair_core.c 不依赖 ESP-IDF（主机自测 host_test 直接编译它），
# src/muse_pair_nimble.c 是 NimBLE 的平台实现与对外接口。
idf_component_register(
    SRCS
        "src/muse_pair_core.c"
        "src/muse_pair_nimble.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    PRIV_REQUIRES mg_link_setup secure_random bt esp_timer esp_hw_support freertos heap log
)
