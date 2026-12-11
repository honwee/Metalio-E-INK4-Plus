# Metalio E-Ink4 固件构建环境（470 / ESP32-S31，以及 397 / ESP32-S3）
#
# espressif/idf:v6.1 即 esp-idf 提交 fff9895c（6.1.0），自带全部芯片的工具链，
# 固件要求 idf >=6.1.0,<6.2.0。不要换成 latest 或 release-v6.1 之外的 6.2+ 镜像。
#
# 本地使用：
#   docker build -t metalio-idf docker/
#   docker run --rm -v "$PWD":/project metalio-idf python tools/firmware/build_board.py 470
FROM espressif/idf:v6.1

# 图片资源打包（esp_mmap_assets）需要，IDF 默认环境不带；
# 缺少时构建在 "Build assets binary" 步骤报 No module named 'qoi-conv'。
RUN . "$IDF_PATH/export.sh" >/dev/null \
 && python -m pip install --no-cache-dir Pillow numpy qoi-conv packaging

# 挂载进来的源码目录属主与容器用户不同，git 会拒绝读取版本信息
RUN git config --system --add safe.directory '*'

WORKDIR /project
