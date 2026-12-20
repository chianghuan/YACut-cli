# syntax=docker/dockerfile:1
# Multi-stage Linux container build for YACut.CLI (Ubuntu 24.04)

ARG YACUT_FLAVOR=agpl
ARG YACUT_ALLOW_GPL_CODECS=ON

FROM ubuntu:24.04 AS builder

ARG YACUT_FLAVOR
ARG YACUT_ALLOW_GPL_CODECS
ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    ca-certificates \
    cmake \
    git \
    ninja-build \
    patchelf \
    pkg-config \
    python3 \
    libavcodec-dev \
    libavformat-dev \
    libavutil-dev \
    libswresample-dev \
    libswscale-dev \
    libopencolorio-dev \
    libvulkan-dev \
    glslang-tools \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

RUN cmake -S /src -B /src/build/docker -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DYACUT_BUILD_CLI=ON \
    -DYACUT_BUILD_DESKTOP_PREVIEW=OFF \
    -DYACUT_BUILD_TESTS=OFF \
    -DYACUT_BUILD_BENCHMARKS=OFF \
    -DYACUT_ALLOW_GPL_CODECS=${YACUT_ALLOW_GPL_CODECS} \
    && cmake --build /src/build/docker --parallel \
    && python3 /src/scripts/package/bundle.py \
        --build-dir /src/build/docker \
        --output-dir /opt/yacut \
        --flavor ${YACUT_FLAVOR}

FROM ubuntu:24.04 AS runtime

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

COPY --from=builder /opt/yacut /opt/yacut

ENV PATH="/opt/yacut/bin:${PATH}"
WORKDIR /work

ENTRYPOINT ["/opt/yacut/bin/yacut"]
CMD ["--help"]
