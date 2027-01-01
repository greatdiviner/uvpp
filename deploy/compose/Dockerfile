# uvppd 容器镜像（PLAN-SIGNALING §14 L9：多节点 compose 编排）。
#
# 两段式：builder 里按需打开 TLS + Redis 编出 uvppd，runtime 只带二进制、证书与 curl
# （curl 是给 compose healthcheck 用的，不是运行时依赖）。
#
#   docker build -f deploy/compose/Dockerfile -t uvppd:dev .
#   docker build -f deploy/compose/Dockerfile -t uvppd:dev --build-arg UVPP_REDIS=OFF .
#
# third_party 是 submodule：先 `git submodule update --init --recursive`，否则构建会缺依赖。

FROM debian:bookworm-slim AS builder

ARG UVPP_REDIS=ON
ARG UVPP_TLS=ON
ARG CMAKE_BUILD_TYPE=Release
ARG JOBS=2

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build git ca-certificates pkg-config \
        perl make \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

# `UVPP_BUILD_APPS` 只编 uvppd（不编测试/基准），容器里不需要它们。
RUN cmake -S . -B build -G Ninja \
        -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE} \
        -DUVPP_TLS=${UVPP_TLS} \
        -DUVPP_REDIS=${UVPP_REDIS} \
        -DUVPP_BUILD_APPS=ON \
        -DUVPP_BUILD_TESTS=OFF \
        -DUVPP_BUILD_BENCHMARKS=OFF \
    && cmake --build build -j"${JOBS}" --target uvppd

FROM debian:bookworm-slim AS runtime

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --system --uid 10001 --home /var/lib/uvppd uvppd

COPY --from=builder /src/build/apps/uvppd /usr/local/bin/uvppd

# 证书目录由 compose 挂进来（deploy/compose/gen-certs.sh 生成）。
VOLUME ["/etc/uvppd/certs"]
USER uvppd

# 7000 = TLS/TCP 信令，7001 = WSS（浏览器），8080 = /healthz /readyz /metrics。
EXPOSE 7000 7001 8080

# 容器里没有 init，uvppd 自己装 SIGTERM 处理器做排空；`--shutdown-grace-ms` 决定最长排空时间。
STOPSIGNAL SIGTERM
ENTRYPOINT ["/usr/local/bin/uvppd"]
