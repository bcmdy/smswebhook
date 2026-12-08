# smswebhook 完整构建与测试环境
#
# 用途：在任意 Linux/WSL/macOS(amd64) 上一键复现本仓库的构建与回归测试，
#       避免每次手工 apt install。内容包含：
#         - gcc / libc6-dev / make            编译主机测试版
#         - gcc-arm-linux-gnueabi             交叉编译前端（ARM32）
#         - python3 / curl                    回归测试依赖
#         - file / tar / gzip                 产物校验与工具链解包
#
# 用法：
#   docker build -t smswebhook-build:jammy .devcontainer/
#   docker run --rm -v "$PWD:/src" -w /src smswebhook-build:jammy sh build.sh all
#   docker run --rm -v "$PWD:/src" -w /src smswebhook-build:jammy \
#       sh scripts/test_response_buffer.sh output/smswebhook-host
#
# 国内网络可用构建参数换源：
#   docker build --build-arg APT_MIRROR=mirrors.aliyun.com \
#                -t smswebhook-build:jammy .devcontainer/
FROM ubuntu:22.04

ARG APT_MIRROR=archive.ubuntu.com

ENV DEBIAN_FRONTEND=noninteractive

RUN set -eux; \
    if [ "$APT_MIRROR" != "archive.ubuntu.com" ]; then \
        sed -i "s|http://archive.ubuntu.com/ubuntu/|http://${APT_MIRROR}/ubuntu/|g; \
                s|http://security.ubuntu.com/ubuntu/|http://${APT_MIRROR}/ubuntu/|g" \
            /etc/apt/sources.list; \
    fi; \
    printf 'Acquire::ForceIPv4 "true";\nAcquire::Retries "3";\n' \
        > /etc/apt/apt.conf.d/99tune; \
    apt-get update; \
    apt-get install -y --no-install-recommends \
        gcc libc6-dev make \
        gcc-arm-linux-gnueabi \
        python3 curl \
        file tar gzip ca-certificates \
        git; \
    rm -rf /var/lib/apt/lists/*; \
    arm-linux-gnueabi-gcc --version | head -1

WORKDIR /src
