# 可复现构建环境。
#
# 为什么不直接用宿主 WSL 的 Ubuntu：宿主上装了什么都可能变，而这个项目的
# 核心主张是「别人能复现」。容器把依赖列表变成代码。
#
# 用法:
#   docker build -t edge-linux-min:build .
#   docker run --rm -v "$PWD:/work" -v "$HOME/work/dl:/dl" -w /work \
#       edge-linux-min:build ./scripts/build.sh
#
# 注意：容器内构建比宿主原生慢 5–20%（overlay 文件系统 + bind mount），
# 日常开发建议用宿主原生，交付复现验证时用容器。

FROM debian:12-slim

# 依赖清单对应 Buildroot 手册「Required packages」一节（Debian 系）。
# 少一个都会在构建中途才报错，所以这里按手册给全。
RUN apt-get update && apt-get install -y --no-install-recommends \
        bc \
        binutils \
        build-essential \
        bzip2 \
        ca-certificates \
        cpio \
        file \
        findutils \
        flex \
        bison \
        g++ \
        gawk \
        gcc \
        git \
        gzip \
        libncurses-dev \
        libssl-dev \
        make \
        patch \
        perl \
        python3 \
        rsync \
        sed \
        tar \
        unzip \
        wget \
        which \
    && rm -rf /var/lib/apt/lists/*

# Buildroot 明确拒绝以 root 身份构建，必须建普通用户。
RUN useradd --create-home --uid 1000 builder
USER builder
WORKDIR /home/builder

# 下载缓存放容器外（挂载到 /dl），避免每次重建容器都要重新下载数 GB 源码。
ENV BR2_DL_DIR=/dl
