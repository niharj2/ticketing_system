FROM ubuntu:26.04 AS deps
RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates git g++ cmake ninja-build pkg-config \
      libdrogon-dev libjsoncpp-dev uuid-dev zlib1g-dev libssl-dev libbrotli-dev \
      libpq-dev libsqlite3-dev libmariadb-dev libyaml-cpp-dev \
      libpqxx-dev libhiredis-dev catch2 \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt .
COPY src src
COPY tests tests

FROM deps AS build
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build

FROM deps AS test
ARG TSAN=OFF
# TSan uses Clang: on ARM64, GCC 15's TSan crashes on any std::condition_variable timed wait.
RUN if [ "$TSAN" = ON ]; then \
      apt-get update && apt-get install -y --no-install-recommends clang libclang-rt-dev && export CXX=clang++; \
    fi \
    && cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTSAN=${TSAN} \
    && cmake --build build --target booking_test
CMD ["build/booking_test"]

FROM ubuntu:26.04 AS runtime
RUN apt-get update && apt-get install -y --no-install-recommends \
      libdrogon1t64 libpq5 libhiredis1.1.0 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/build/server /src/build/fake_payments /usr/local/bin/
USER 1000
CMD ["server"]
