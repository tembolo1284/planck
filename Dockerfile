# syntax=docker/dockerfile:1

# ============================================================
# Build stage
# ============================================================

FROM ubuntu:24.04 AS builder

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        gcc-13 \
        g++-13 \
        cmake \
        ninja-build \
    && rm -rf /var/lib/apt/lists/*

ENV CC=gcc-13
ENV CXX=g++-13

WORKDIR /src

COPY . .

RUN cmake -S . -B /build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DPLANCK_NATIVE=OFF \
        -DPLANCK_BUILD_TESTS=OFF \
        -DPLANCK_BUILD_CAPI=OFF \
        -DPLANCK_BUILD_APPS=ON \
        -DPLANCK_BUILD_BENCH=ON \
    && cmake --build /build \
        --target planckd planck-loadgen \
        --parallel

# ============================================================
# Runtime stage
# ============================================================

FROM ubuntu:24.04 AS runtime

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        libstdc++6 \
        libgcc-s1 \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --gid 10001 planck \
    && useradd --uid 10001 \
        --gid 10001 \
        --no-create-home \
        --shell /usr/sbin/nologin \
        planck \
    && install -d -o planck -g planck /var/lib/planck

COPY --from=builder \
    /build/apps/planckd \
    /usr/local/bin/planckd

COPY --from=builder \
    /build/bench/planck-loadgen \
    /usr/local/bin/planck-loadgen

WORKDIR /var/lib/planck

USER planck:planck

EXPOSE 9000/tcp
EXPOSE 30000/udp

STOPSIGNAL SIGTERM

ENTRYPOINT ["/usr/local/bin/planckd"]

CMD ["--help"]
