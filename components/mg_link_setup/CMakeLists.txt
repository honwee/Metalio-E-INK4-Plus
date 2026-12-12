# mg_link_setup：muse-gadget-sdk 的可移植 Muse Link 配对核心（Link setup v5），原样 vendoring。
# 来源与版本见 UPSTREAM，许可证见 LICENSE（Apache-2.0）。源码不在本仓库修改。
#
# 编译开关必须对「所有包含 mg_link_setup.h 的源文件」一致（它们决定 mgls_t / mgls_config_t /
# 工作区的大小），所以用 PUBLIC 定义传给依赖方（components/muse_pair）。
idf_component_register(
    SRCS
        "src/mg_link_setup.c"
        "src/mgls_util.c"
        "src/mg_token_proof.c"
        "src/crypto/mgls_crypto_psa.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src" "src/crypto" "protocols"
    REQUIRES mbedtls
)

# ESP32-S31 上 <psa/crypto.h> 间接带进来的 ROM 头文件里有个叫 STATUS 的 typedef，与
# mg_link_setup.c 的静态数组 STATUS[] 重名。上游源码不改：给这一个文件强制前置包含
# port/mgls_esp_prelude.h（说明见该文件）。
set_source_files_properties("src/mg_link_setup.c" PROPERTIES
    COMPILE_OPTIONS "-include;${CMAKE_CURRENT_LIST_DIR}/port/mgls_esp_prelude.h")

# Wi-Fi 步骤（设备自己联网）+ PSA 加密后端（复用固件里已有的 mbedTLS，省掉 micro-ecc 与软件 AES/SHA）。
target_compile_definitions(${COMPONENT_LIB} PUBLIC MGLS_ENABLE_WIFI=1 MGLS_CRYPTO_PSA)

if(CONFIG_MUSE_PAIR_CORE_LOG)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC MGLS_ENABLE_LOG=1)
else()
    target_compile_definitions(${COMPONENT_LIB} PUBLIC MGLS_ENABLE_LOG=0)
endif()

# 仅台架构建：模拟按键确认。定义后上游把 MGLS_RELEASE 置 0，发布固件必须保持关闭。
if(CONFIG_MUSE_PAIR_BENCH)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC MGLS_ENABLE_SIMULATED_PRESS)
endif()
