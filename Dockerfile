# Reproducible build and test environment (the toolchain every committed number was measured with).
#   docker build -t lfme .
#   docker run --rm lfme                     # full test suite
#   docker run --rm lfme ./matching_bench 1000000
FROM ubuntu:22.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        g++ cmake make && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY include include
COPY src src
COPY tests tests
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j"$(nproc)"
WORKDIR /src/build
CMD ["ctest", "--output-on-failure"]
