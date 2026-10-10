FROM opensuse/tumbleweed:latest

RUN zypper --non-interactive refresh && \
    zypper --non-interactive install --no-recommends \
        bash \
        ca-certificates \
        Catch2-devel \
        clang \
        clang-devel \
        cmake \
        gcc-c++ \
        git \
        libbrotli-devel \
        libdeflate-devel \
        libopenssl-devel \
        liburing-devel \
        libzstd-devel \
        libc++-devel \
        libc++abi-devel \
        ninja \
        pkgconf-pkg-config \
        postgresql-devel \
        python3 \
        python3-pip \
        libnghttp2-devel \
        xxhash-devel && \
    python3 -m pip install --break-system-packages --no-cache-dir "cmake>=4.2" ninja && \
    zypper clean --all

ENV PATH="/usr/local/bin:${PATH}"
