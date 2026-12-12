# muse_link：Muse Gadget 的 Wi-Fi 会话层。
# 协议参考 muse-gadget-sdk（Apache-2.0）。SPDX-License-Identifier: Apache-2.0
#
# src/core 不依赖 ESP-IDF（主机自测 test/host 直接编译它），src/port 是 ESP-IDF 的平台实现。
idf_component_register(
    SRCS
        "src/core/ml_ws.cpp"
        "src/core/ml_proto.cpp"
        "src/core/ml_session.cpp"
        "src/core/ml_service.cpp"
        "src/port/ml_platform_esp.cpp"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src/core"
    PRIV_REQUIRES
        noise_core espressif__cjson esp-tls esp_http_client mbedtls
        esp_timer esp_hw_support lwip freertos heap log
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
