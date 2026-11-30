# hs_server container image.
#
#   docker build -t hs-server .
#   docker run --rm -p 8080:8080 -v "$PWD/public:/srv/www:ro" hs-server
#
# Build stage and runtime share one Debian release, so the binary runs against
# the same glibc and OpenSSL it was built with.

# ---- build ---------------------------------------------------------------------------
FROM debian:trixie AS build

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
        g++ cmake ninja-build libssl-dev ca-certificates \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

# Only the server: no tests, examples, benchmarks or the legacy Windows program.
RUN cmake -S . -B /build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DHS_BUILD_TESTS=OFF -DHS_BUILD_EXAMPLES=OFF -DHS_BUILD_LEGACY=OFF \
        -DHS_WARNINGS_AS_ERRORS=ON \
 && cmake --build /build --target hs_server \
 && cmake --install /build --prefix /install --strip

# ---- runtime -------------------------------------------------------------------------
FROM debian:trixie-slim

LABEL org.opencontainers.image.title="hs-server" \
      org.opencontainers.image.description="Multithreaded HTTP/HTTPS static file server in modern C++" \
      org.opencontainers.image.licenses="MIT"

RUN apt-get update \
 && apt-get install -y --no-install-recommends libssl3t64 \
 && rm -rf /var/lib/apt/lists/* \
 && useradd --system --uid 10001 --no-create-home --shell /usr/sbin/nologin hs \
 && mkdir -p /srv/www /etc/hs-server

COPY --from=build /install/bin/hs_server /usr/local/bin/hs_server
COPY --from=build /install/share/hs-server/server.example.toml /etc/hs-server/server.example.toml
COPY --from=build /install/share/doc/hs-server/LICENSE /usr/share/doc/hs-server/LICENSE

# Unprivileged: the files are mounted read-only, and nothing in the image is writable
# by this user.
USER hs
EXPOSE 8080

# bash's /dev/tcp needs no extra tools. Assumes plain HTTP on 8080: with TLS enabled,
# override HEALTHCHECK or probe /healthz from the orchestrator instead.
HEALTHCHECK --interval=30s --timeout=3s --start-period=5s --retries=3 \
    CMD ["bash", "-c", "exec 3<>/dev/tcp/127.0.0.1/8080 && printf 'GET /healthz HTTP/1.1\\r\\nHost: localhost\\r\\nConnection: close\\r\\n\\r\\n' >&3 && head -n1 <&3 | grep -q ' 200 '"]

# docker stop sends SIGTERM: hs_server finishes in-flight responses, then exits 0.
STOPSIGNAL SIGTERM
ENTRYPOINT ["/usr/local/bin/hs_server"]
CMD ["--root", "/srv/www", "--listen", "0.0.0.0:8080"]
