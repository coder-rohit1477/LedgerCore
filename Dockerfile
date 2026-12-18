# ledgercore-server in a container:
#   docker build -t ledgercore .
#   docker run --rm -p 8080:8080 -v ledgercore-data:/data ledgercore
#
# Two stages: the toolchain builds the server, and the runtime image holds
# only the binary. The data directory is a volume, so the ledger outlives
# the container; `docker stop` sends SIGTERM, which finishes in-flight
# requests and checkpoints before exiting.

FROM ubuntu:24.04 AS build
RUN apt-get update \
 && apt-get install -y --no-install-recommends g++ cmake make git ca-certificates \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake -S . -B /build -DCMAKE_BUILD_TYPE=Release -DLEDGERCORE_BUILD_SERVER=ON -DLEDGERCORE_BUILD_TESTS=OFF \
 && cmake --build /build --parallel "$(nproc)" --target ledgercore_server ledgercore_cli

FROM ubuntu:24.04
COPY --from=build /build/src/server/ledgercore-server /build/src/cli/ledgercore /usr/local/bin/
RUN useradd --system --uid 10001 ledgercore && mkdir /data && chown ledgercore /data
USER ledgercore
VOLUME /data
EXPOSE 8080
# The server binds to loopback by default; inside a container it must
# listen on all interfaces for the published port to reach it.
ENTRYPOINT ["ledgercore-server", "--data-dir", "/data", "--host", "0.0.0.0", "--port", "8080"]
