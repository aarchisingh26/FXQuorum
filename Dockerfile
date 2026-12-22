FROM ubuntu:24.04 AS build

ARG PROMETHEUS_CPP_VERSION=v1.3.0
ARG DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates git cmake ninja-build clang-18 libstdc++-13-dev \
      libboost-dev nlohmann-json3-dev libgtest-dev \
 && rm -rf /var/lib/apt/lists/*

ENV CC=clang-18 CXX=clang++-18

RUN git clone --depth 1 --branch ${PROMETHEUS_CPP_VERSION} https://github.com/jupp0r/prometheus-cpp.git /tmp/prometheus-cpp \
 && cmake -S /tmp/prometheus-cpp -B /tmp/prometheus-cpp/build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DENABLE_PULL=OFF -DENABLE_PUSH=OFF \
      -DENABLE_COMPRESSION=OFF -DENABLE_TESTING=OFF -DUSE_THIRDPARTY_LIBRARIES=OFF \
 && cmake --build /tmp/prometheus-cpp/build \
 && cmake --install /tmp/prometheus-cpp/build \
 && rm -rf /tmp/prometheus-cpp

WORKDIR /src
COPY CMakeLists.txt CMakePresets.json ./
COPY include include
COPY src src
COPY apps apps
COPY tests tests
COPY benchmarks benchmarks
COPY configs configs

RUN cmake --preset release -DFXQ_BUILD_BENCH=OFF \
 && cmake --build --preset release \
 && ctest --preset release -j "$(nproc)"

FROM ubuntu:24.04

RUN apt-get update \
 && apt-get install -y --no-install-recommends curl \
 && rm -rf /var/lib/apt/lists/* \
 && useradd --system --uid 10001 --no-create-home fxq

COPY --from=build /src/build/release/fxquorum /src/build/release/fxq_simulator /src/build/release/fxq_replay \
     /src/build/release/fxq_experiment /usr/local/bin/
COPY configs /etc/fxquorum/configs

USER fxq
EXPOSE 8080
HEALTHCHECK --interval=5s --timeout=2s --start-period=5s --retries=3 \
  CMD curl -fsS http://127.0.0.1:8080/healthz || exit 1

ENTRYPOINT ["fxquorum", "--config", "/etc/fxquorum/configs/default.json", "--listen", "0.0.0.0:8080"]
