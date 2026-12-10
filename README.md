# nvecd

[![CI](https://img.shields.io/github/actions/workflow/status/libraz/nvecd/ci.yml?branch=main&label=CI)](https://github.com/libraz/nvecd/actions)
[![Version](https://img.shields.io/github/v/release/libraz/nvecd?label=version)](https://github.com/libraz/nvecd/releases)
[![codecov](https://codecov.io/gh/libraz/nvecd/branch/main/graph/badge.svg)](https://codecov.io/gh/libraz/nvecd)
[![License](https://img.shields.io/badge/license-MIT-blue)](https://github.com/libraz/nvecd/blob/main/LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue?logo=c%2B%2B)](https://en.cppreference.com/w/cpp/17)
[![Platform](https://img.shields.io/badge/platform-Linux%20%7C%20macOS-lightgrey)](https://github.com/libraz/nvecd)
[![Docker](https://img.shields.io/badge/docker-ghcr.io-2496ed?logo=docker&logoColor=white)](https://github.com/libraz/nvecd/pkgs/container/nvecd)

**nvecd answers "what goes with this item" and "what resembles it" from one in-memory server.** It keeps two signals about the same items, the vectors you assign to them and the record of which items were acted on together, and answers a query from either one or from both blended into one ranking. It runs on Linux and macOS as a single process, and it stores vectors without producing them.

📖 **[Documentation](docs/en/introduction.md)** &nbsp;·&nbsp; **[Getting started](docs/en/getting-started.md)** &nbsp;·&nbsp; **[Use cases](docs/en/use-cases/index.md)**

> nvecd is pre-1.0: the wire protocol and the configuration keys can still change between versions. Security issues are best reported through a private GitHub advisory rather than a public issue.

![Events and vectors are maintained separately and fused at query time](docs/images/overview.svg)

## What it does

- **Co-occurrence from events** — ranks items by what was acted on together, from the first event, with no embedding model and no training step. [Events and co-occurrence](docs/en/events-and-co-occurrence.md)
- **Vector search** — finds the items nearest to a stored item or to a query vector; vectors are optional and can be added later. [Vector search](docs/en/vector-search.md)
- **Fusion** — blends both rankings in one query, by a fixed weight or by each item's data density, so a new item is ranked mostly by its vector and a well-observed one mostly by its behaviour. [Fusion](docs/en/fusion.md)
- **Recommendations and popularity** — `REC` recommends from a context's recent events and `TOP` ranks items by popularity. [Recommendations](docs/en/use-cases/recommendations.md) · [Real-time feed](docs/en/use-cases/real-time-feed.md)
- **Decay and deletion** — events carry a timestamp and age out; `CTXDEL` forgets a context and takes its contribution back out, and `ITEMDEL` removes an item from every store. [Events and co-occurrence](docs/en/events-and-co-occurrence.md)
- **Filters and diversity** — narrows results by item metadata, caps them per metadata value and cuts them off below a score. [TCP protocol](docs/en/protocol.md)
- **Persistence and replication** — snapshots and a write-ahead log make a restart recoverable, and replicas serve reads from a full copy. [Persistence](docs/en/persistence.md) · [Replication](docs/en/replication.md)
- **Interfaces** — a text protocol over TCP, a JSON API over HTTP, a C++ and C client library, and `nvecd-cli`. [TCP protocol](docs/en/protocol.md) · [HTTP API](docs/en/http-api.md) · [Client library](docs/en/client-library.md)

## Installation

RPM packages (Enterprise Linux 9 and 10) and DEB packages (Ubuntu 22.04 and 24.04) for `x86_64` and `aarch64` are attached to each [release](https://github.com/libraz/nvecd/releases). For another distribution release, change `el9` or `noble` in the file name; for ARM, change `x86_64` to `aarch64` in an RPM name and `amd64` to `arm64` in a DEB name. For another nvecd version, change `v0.9.1` in the URL and `0.9.1` in the file name. [Installation](docs/en/installation.md#install-from-a-package) shows how to check a package against `SHA256SUMS`:

```bash
# Enterprise Linux 9, x86_64
sudo dnf install https://github.com/libraz/nvecd/releases/download/v0.9.1/nvecd-0.9.1-1.el9.x86_64.rpm
# Ubuntu 24.04, amd64
curl -fLO https://github.com/libraz/nvecd/releases/download/v0.9.1/nvecd_0.9.1-1.noble_amd64.deb
sudo apt install ./nvecd_0.9.1-1.noble_amd64.deb

sudo cp /etc/nvecd/config.yaml.example /etc/nvecd/config.yaml
sudo systemctl enable --now nvecd
```

The container image is `ghcr.io/libraz/nvecd` for `linux/amd64` and `linux/arm64`. It listens on `0.0.0.0` but admits only loopback clients until you mount a configuration that sets `network.allow_cidrs`:

```bash
docker run -d -p 11017:11017 -v "$PWD/config.yaml:/etc/nvecd/config.yaml:ro" -v nvecd-data:/var/lib/nvecd ghcr.io/libraz/nvecd:0.9.1
```

To build from source you need a C++17 compiler (GCC 9+ or Clang 10+), CMake 3.15+ and the zlib development files, plus a Python 3 interpreter when tests are built (the default). Every other dependency is fetched during configuration.

```bash
git clone https://github.com/libraz/nvecd.git
cd nvecd
make                 # produces build/bin/nvecd, build/bin/nvecd-cli and build/lib/libnvecdclient
sudo make install    # optional: installs under /usr/local
```

[Installation](docs/en/installation.md) covers the files a package installs, the image's default configuration and volume, the install prefix and running as a service.

## Getting started

```bash
# The example configuration keeps snapshots under /var/lib/nvecd; point it somewhere writable.
sed 's|/var/lib/nvecd/snapshots|/tmp/nvecd-data|' examples/config.yaml > /tmp/nvecd.yaml
./build/bin/nvecd -c /tmp/nvecd.yaml         # listening on 127.0.0.1:11017
```

```bash
# What was acted on together. No vectors involved.
./build/bin/nvecd-cli -p 11017 EVENT alice ADD widget 100
./build/bin/nvecd-cli -p 11017 EVENT alice ADD gasket 80
./build/bin/nvecd-cli -p 11017 EVENT bob   ADD widget 100
./build/bin/nvecd-cli -p 11017 EVENT bob   ADD flange 95

./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=events
# (2 results)
# 1) flange (score: 9500.0000)
# 2) gasket (score: 8000.0000)

# Give the same items vectors, and content similarity becomes available too.
./build/bin/nvecd-cli -p 11017 VECSET widget 0.10 0.20 0.30 0.40
./build/bin/nvecd-cli -p 11017 VECSET gasket 0.15 0.18 0.32 0.41

./build/bin/nvecd-cli -p 11017 SIM widget 10 mode=fusion
# (2 results)
# 1) gasket (score: 0.5972)
# 2) flange (score: 0.4000)

./build/bin/nvecd-cli -p 11017 SIMV 10 0.5 0.3 0.2 0.1          # nearest to a query vector
# (2 results)
# 1) gasket (score: 0.6569)
# 2) widget (score: 0.6139)
```

The third query reorders the first one's answer because `gasket` gained a vector and `flange` has none. [Getting started](docs/en/getting-started.md) walks through a longer session and explains each score.

## Build from source

```bash
make              # configure and build into build/
make test         # build, then run CTest
make e2e-test     # Python end-to-end suite against the built server
make format       # apply clang-format
```

`make` builds Release by default, so `make test` runs the tests against the optimised build; `make CMAKE_OPTIONS="-DCMAKE_BUILD_TYPE=Debug" configure` gives a tree with assertions. Build options are listed in [Installation](docs/en/installation.md), and the test tiers in [Development](docs/en/development.md).

## Documentation

The documentation lives in [`docs/en`](docs/en/introduction.md), with a Japanese edition in `docs/ja`.

- **Learn** — [Introduction](docs/en/introduction.md) · [Getting started](docs/en/getting-started.md) · [Events and co-occurrence](docs/en/events-and-co-occurrence.md) · [Vector search](docs/en/vector-search.md) · [Fusion](docs/en/fusion.md)
- **Guides** — [Recommendations](docs/en/use-cases/recommendations.md) · [E-commerce](docs/en/use-cases/e-commerce.md) · [Real-time feed](docs/en/use-cases/real-time-feed.md) · [Semantic search](docs/en/use-cases/semantic-search.md) · [Query cache](docs/en/caching.md) · [Persistence](docs/en/persistence.md) · [Replication](docs/en/replication.md)
- **Reference** — [TCP protocol](docs/en/protocol.md) · [HTTP API](docs/en/http-api.md) · [Client library](docs/en/client-library.md) · [Configuration](docs/en/configuration.md) · [Architecture](docs/en/architecture.md) · [Benchmarks](docs/en/benchmarks.md)

## Non-goals

- **No embeddings.** nvecd stores and searches vectors; it does not produce them. Encode items with whatever model you already use and send the result with `VECSET`.
- **One writable node.** The dataset lives in the memory of one process. [Replicas](docs/en/replication.md) can serve reads from a full copy, but writes go to the primary only. There is no sharding and no cross-node query.
- **Memory-resident.** Snapshots and a write-ahead log make a restart recoverable, but nothing is served from disk. A dataset larger than RAM is out of scope.
- **No model serving.** Ranking is a weighted merge of two score lists, not an inference step.

## License

[MIT](LICENSE)
