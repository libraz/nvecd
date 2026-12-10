# Builder stage
FROM ubuntu:26.04 AS builder

# Required: docker build --build-arg NVECD_VERSION=x.y.z
ARG NVECD_VERSION
ARG BUILD_JOBS=4
ARG DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y \
    build-essential \
    cmake \
    git \
    ca-certificates \
    pkg-config \
    zlib1g-dev \
    libreadline-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

# .git is not in the build context, so the version comes from the build argument only.
RUN test -n "${NVECD_VERSION}" || { echo "NVECD_VERSION build argument is required" >&2; exit 1; } && \
    cmake -S . -B /build \
          -DCMAKE_BUILD_TYPE=Release \
          -DBUILD_TESTS=OFF \
          -DNVECD_PORTABLE_BUILD=ON \
          -DCMAKE_INSTALL_PREFIX=/usr/local && \
    cmake --build /build -j "${BUILD_JOBS}" && \
    DESTDIR=/install cmake --install /build

# The image's configuration must pass the server's own check.
RUN /install/usr/local/bin/nvecd -t -c support/docker/config.yaml

# Runtime stage
FROM ubuntu:26.04

ARG DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y \
    libstdc++6 \
    zlib1g \
    libreadline8t64 \
    ca-certificates \
    curl \
    && rm -rf /var/lib/apt/lists/*

# The base image's "ubuntu" account holds UID/GID 1000.
RUN userdel --remove ubuntu && \
    groupadd -g 1000 nvecd && \
    useradd -M -u 1000 -g nvecd -d /var/lib/nvecd -s /usr/sbin/nologin nvecd

COPY --from=builder /install/usr/local/bin/nvecd /install/usr/local/bin/nvecd-cli /usr/local/bin/
COPY --from=builder /install/usr/local/etc/nvecd/config.yaml.example /install/usr/local/etc/nvecd/config-schema.json /etc/nvecd/
COPY --chmod=0644 support/docker/config.yaml /etc/nvecd/config.yaml

RUN mkdir -p /var/lib/nvecd/snapshots /var/lib/nvecd/wal && \
    chown nvecd:nvecd /var/lib/nvecd /var/lib/nvecd/snapshots /var/lib/nvecd/wal && \
    chmod 0750 /var/lib/nvecd && \
    chmod 0700 /var/lib/nvecd/snapshots /var/lib/nvecd/wal

VOLUME /var/lib/nvecd
WORKDIR /var/lib/nvecd
USER nvecd

EXPOSE 11017 8080

# Holds for the image's configuration; a replaced configuration may need --health-cmd or --no-healthcheck.
# Startup recovery runs before the HTTP listener opens and grows with the snapshot and WAL tail, so the
# start period is long; the first passing probe ends it, and a startup that fails exits instead of hanging.
HEALTHCHECK --interval=10s --timeout=3s --start-period=5m --retries=3 \
    CMD curl -fsS http://127.0.0.1:8080/health/live || exit 1

ENTRYPOINT ["/usr/local/bin/nvecd"]
CMD ["-c", "/etc/nvecd/config.yaml"]
