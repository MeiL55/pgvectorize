FROM ubuntu:22.04 AS base

ENV DEBIAN_FRONTEND=noninteractive

COPY docker/setup.sh /tmp/setup.sh
RUN bash /tmp/setup.sh && rm /tmp/setup.sh

WORKDIR /src

# --- Dev target: mount source via volume, includes editor/debug tooling ---
FROM base AS dev

RUN apt-get update && apt-get install -y \
  git gdb clangd sudo \
  && rm -rf /var/lib/apt/lists/*

# Allow postgres user to run cmake --install without password
RUN mkdir -p /etc/sudoers.d && \
  echo 'postgres ALL=(root) NOPASSWD: /usr/bin/cmake' >> /etc/sudoers.d/postgres

# --- CI test target: copies source and runs build+test at image build time ---
FROM base AS test

COPY cmake/ cmake/
COPY include/ include/
COPY src/ src/
COPY sql/ sql/
COPY expected/ expected/
COPY CMakeLists.txt .

RUN mkdir build && cd build && cmake .. && make -j$(nproc)
RUN cd build && cmake --install .
RUN chown -R postgres:postgres /src/build

USER postgres
RUN cd build && ctest --output-on-failure

