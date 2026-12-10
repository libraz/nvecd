# Installation

This page covers installing nvecd from a package or a container image, building it from source, running the server and diagnosing a build or startup that fails.

## Supported platforms

nvecd builds and runs on Linux and macOS, on x86_64 and on 64-bit ARM. The build assumes a POSIX system with `epoll` or `kqueue` available to the I/O reactor; there is no Windows build.

Continuous integration builds and tests on Ubuntu only. macOS is supported and the build carries macOS-specific configuration, but no automated job exercises it, so a macOS regression is found by whoever builds there.

## Install from a package

Each release page on [GitHub](https://github.com/libraz/nvecd/releases) carries RPM packages for Enterprise Linux 9 and 10 (`x86_64`, `aarch64`) and DEB packages for Ubuntu 22.04 and 24.04 (`amd64`, `arm64`), with a `SHA256SUMS` file for all of them.

| Distribution | File name |
|---|---|
| Enterprise Linux 9, 10 | `nvecd-<version>-1.el<N>.<arch>.rpm` |
| Ubuntu 22.04 (`jammy`), 24.04 (`noble`) | `nvecd_<version>-1.<codename>_<arch>.deb` |

`<arch>` is `x86_64` or `aarch64` in an RPM name and `amd64` or `arm64` in a DEB name. Each file is published at `https://github.com/libraz/nvecd/releases/download/v<version>/<file name>`, and `dnf` installs an RPM straight from that address:

```bash
sudo dnf install https://github.com/libraz/nvecd/releases/download/v0.9.0/nvecd-0.9.0-1.el9.x86_64.rpm
```

`apt` does not install from a URL, so download the DEB, check it against `SHA256SUMS` and install it:

```bash
curl -fLO https://github.com/libraz/nvecd/releases/download/v0.9.0/nvecd_0.9.0-1.noble_amd64.deb
curl -fLO https://github.com/libraz/nvecd/releases/download/v0.9.0/SHA256SUMS
sha256sum --check --ignore-missing SHA256SUMS
sudo apt install ./nvecd_0.9.0-1.noble_amd64.deb
```

To check an RPM against `SHA256SUMS` before installing it, download it the same way and install the local file with `sudo dnf install ./<file name>`. A package installs these files:

| Path | Contents |
|---|---|
| `/usr/bin/nvecd`, `/usr/bin/nvecd-cli` | The server and the CLI |
| `/usr/lib/systemd/system/nvecd.service` | The service unit, with `ExecStart` pointing at `/usr/bin/nvecd` |
| `/etc/nvecd/config.yaml.example` | The annotated example configuration |
| `/etc/nvecd/config-schema.json` | The schema the server validates configuration against |

The package also creates the user and group `nvecd`, the directory `/var/lib/nvecd` with mode `0750`, and `/var/lib/nvecd/snapshots` and `/var/lib/nvecd/wal` with mode `0700`, all owned by `nvecd`. It ships only the server and the CLI: the client library, its headers and the CMake and pkg-config files are installed by building from source.

The package never creates `/etc/nvecd/config.yaml` and never enables, starts or restarts the service. The unit starts the server with `-c /etc/nvecd/config.yaml`, and the server exits when that file is missing. Copy the example into place, edit the copy, then enable the service:

```bash
sudo cp /etc/nvecd/config.yaml.example /etc/nvecd/config.yaml
sudo systemctl enable --now nvecd
```

Upgrading replaces `/etc/nvecd/config.yaml.example` and `/etc/nvecd/config-schema.json` with the new version's files and leaves `/etc/nvecd/config.yaml` alone. If either of the two was edited, the RPM keeps the edited copy as `.rpmsave` and the DEB asks which one to keep. A running service keeps running the old binary until it is restarted. Removing the package stops the service and deletes the binaries and the unit but keeps the `nvecd` user and everything under `/var/lib/nvecd`, so snapshots and write-ahead log segments survive. The DEB also keeps the two files under `/etc/nvecd` until the package is purged.

A host that installed nvecd from source should run `make uninstall` first. Otherwise two copies of the binary sit in `/usr/local/bin` and `/usr/bin`, and whichever comes first on `PATH` runs.

## Container image

The image is published as `ghcr.io/libraz/nvecd` for `linux/amd64` and `linux/arm64`. Each release is tagged `X.Y.Z` and `X.Y`, and `latest` follows the highest released version; there is no major-only tag while the version is 0.x. The image runs as the user `nvecd` (uid 1000) and starts the server with `/etc/nvecd/config.yaml`.

The image reads no environment variable for configuration; configuration is a file. The default file is the one the image ships, and it sets four keys:

| Key | Value | Why |
|---|---|---|
| `api.tcp.bind` | `0.0.0.0` | A published port reaches the server |
| `api.http.bind` | `0.0.0.0` | A published port reaches the HTTP API |
| `api.http.enabled` | `true` | The health check calls the HTTP API |
| `network.monitoring_allow_cidrs` | `127.0.0.1/32` | The health check connects from loopback |

`network.allow_cidrs` keeps its default of loopback only, so a client outside the container is refused until a configuration that sets `network.allow_cidrs` is mounted at `/etc/nvecd/config.yaml`. Save this as `config.yaml`, replacing the ranges with the networks your clients connect from:

```yaml
api:
  tcp:
    bind: "0.0.0.0"
  http:
    enabled: true
    bind: "0.0.0.0"
network:
  allow_cidrs:
    - "10.0.0.0/8"
    - "172.16.0.0/12"
    - "192.168.0.0/16"
  monitoring_allow_cidrs:
    - "127.0.0.1/32"
```

Then run the container with that file and a named volume for the data:

```bash
docker run -d --name nvecd \
  -p 11017:11017 -p 8080:8080 \
  -v "$PWD/config.yaml:/etc/nvecd/config.yaml:ro" \
  -v nvecd-data:/var/lib/nvecd \
  ghcr.io/libraz/nvecd:0.9.0
```

The image exposes `11017` and `8080`. The replication port is not exposed by default.

- **Passwords.** `-e NVECD_SECURITY_REQUIREPASS=<value>` and `-e NVECD_REPLICATION_PASSWORD=<value>` work as they do outside a container, because the server reads them itself.
- **Data volume.** A named volume mounted at `/var/lib/nvecd` inherits the owner the image sets. A bind mount must be owned by uid 1000 and not writable by group or others, or the server exits at startup.
- **Health check.** The image probes the HTTP API on port `8080` from loopback. If a replaced configuration disables HTTP, changes the port or leaves loopback in neither `network.allow_cidrs` nor `network.monitoring_allow_cidrs`, the container reports unhealthy; pass `--health-cmd` with a probe that fits, or `--no-healthcheck`. The HTTP listener opens only after startup recovery has loaded the snapshot and replayed the WAL, so the image gives the probe a five-minute start period; the first passing probe ends it early. A recovery that takes longer reports unhealthy until it finishes; raise the period with `--health-start-period`. The probe's connection counts against `performance.max_connections` like any other connection, so while the limit is reached the probe is answered `503` and the container reports unhealthy until a connection closes.
- **CLI.** Run `docker exec -it nvecd nvecd-cli`.
- **Arguments.** Arguments after the image name go to the server, so `docker run ghcr.io/libraz/nvecd:0.9.0 --version` prints the server's version.

## Compiler and CMake requirements

- CMake 3.15 or later.
- A C++17 compiler: GCC 9 or later, or Clang 10 or later. The build sets flags that only GCC and Clang accept; no other compiler is configured for.
- zlib development headers, found with `find_package(ZLIB REQUIRED)`.
- A pthreads implementation, found with `find_package(Threads REQUIRED)`.
- A Python 3 interpreter, required at configure time whenever tests are built, which is the default. Configuration fails without it.
- Optionally `readline`. When it is found, `nvecd-cli` gets tab completion and history; when it is not, the CLI builds without them.

These versions are the compatibility floor for the whole project and are not restated on other pages.

## Bundled dependencies

Seven dependencies are fetched by CMake's `FetchContent` at configure time and built as part of the project. Nothing needs to be installed for them, but the first configure of a clean tree needs network access.

| Dependency | Used for |
|---|---|
| yaml-cpp | Parsing the YAML configuration file |
| GoogleTest | The test suite; fetched only when `BUILD_TESTS` is on |
| spdlog | Server logging |
| lz4 | Compressing cached query results |
| nlohmann/json | JSON request and response bodies on the HTTP API |
| cpp-httplib | The HTTP server |
| json-schema-validator | Validating the configuration against the embedded schema |

Each is pinned to an immutable tag or commit, so a clean build resolves to the same sources every time. On macOS, Homebrew prefixes are added to `CMAKE_PREFIX_PATH` for `find_package` and `find_library` only, and deliberately not to the include path, so a Homebrew copy of one of these libraries cannot shadow the pinned one.

## System packages

### Debian and Ubuntu

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake git python3 zlib1g-dev
```

Optional, for the CLI's line editing and for the formatting and lint targets:

```bash
sudo apt-get install -y libreadline-dev clang-format clang-tidy
```

### macOS

Install the Xcode command line tools, then the build tools:

```bash
xcode-select --install
brew install cmake
```

Optional, for the same reasons as above:

```bash
brew install readline llvm
```

`clang-format` and `clang-tidy` ship inside the `llvm` formula rather than with the command line tools, and the formula is not linked into `PATH` by default.

## Building with make

The `Makefile` wraps CMake. It configures into `build/`, then builds with one job per detected core.

```bash
git clone https://github.com/libraz/nvecd.git
cd nvecd
make
```

The wrapper passes no build type, and a configure that is given none selects `Release`, so a plain `make` produces an optimised build. For a debug build, pass the build type through to the configure step:

```bash
make CMAKE_OPTIONS="-DCMAKE_BUILD_TYPE=Debug" configure
make
```

`CMAKE_OPTIONS` is read by the `configure` target only. Once `build/` holds a CMake cache, later `make` invocations reuse it: `BUILD_TESTS` and the install prefix are passed to CMake only when set on the command line or in the environment (`make PREFIX=/opt/nvecd install`, `make BUILD_TESTS=OFF configure`), so values chosen at configure time persist. Changing any other option means re-running `configure`.

## Building with CMake directly

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

Binaries land in `build/bin/` and libraries in `build/lib/`, regardless of which of the two paths configured the tree.

## Build types

| Build type | Flags added |
|---|---|
| `Debug` | `-g -O0 -fno-omit-frame-pointer` |
| `Release` | `-O3 -DNDEBUG` |
| `RelWithDebInfo` | CMake's defaults for the type |
| (unset) | Treated as `Release` |

Every build also gets `-Wall -Wextra -Wpedantic` and an architecture flag chosen by `NVECD_PORTABLE_BUILD`, described below. nvecd's own targets additionally promote `-Wswitch` to an error, so adding an enumerator breaks the build at every switch that decides something about it.

## CMake options

| Option | Default | Effect |
|---|---|---|
| `BUILD_TESTS` | `ON` | Builds the test executables, fetches GoogleTest and requires a Python 3 interpreter |
| `ENABLE_ASAN` | `OFF` | Adds `-fsanitize=address -fno-omit-frame-pointer` |
| `ENABLE_TSAN` | `OFF` | Adds `-fsanitize=thread` |
| `ENABLE_COVERAGE` | `OFF` | Adds `--coverage -O0 -g` and defines the `coverage` and `coverage-clean` targets |
| `NVECD_PORTABLE_BUILD` | off | Selects a baseline architecture instead of tuning for the build host |

`NVECD_PORTABLE_BUILD` decides the architecture flag. Left off, the build gets `-march=native`, which tunes for the machine doing the compiling and produces a binary that may fault with an illegal instruction on an older CPU. Turned on, the build gets `-march=x86-64` on x86_64 or `-march=armv8-a` on 64-bit ARM, which runs anywhere in that architecture family. Turn it on whenever the build host and the run host are not the same machine; continuous integration builds with it on.

Unlike the four options above, `NVECD_PORTABLE_BUILD` is not declared with CMake's `option()` command. It has no cache entry, no help text and does not appear in `cmake -LH` output, so nothing advertises it. Set it explicitly:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DNVECD_PORTABLE_BUILD=ON
```

Sanitizers are mutually exclusive: a build with both `ENABLE_ASAN` and `ENABLE_TSAN` on does not link.

The version comes from the `NVECD_VERSION` environment variable when it is set; otherwise it is the tag reported by `git describe --tags --abbrev=0` with any leading `v` removed, or a default recorded in `CMakeLists.txt` when no tag is reachable. That one value is the project version: it is compiled into the binary (`--version`, `INFO`, `GET /info`) and sets the client library version and the CMake package version.

## Artifacts

A completed build produces three things:

- `build/bin/nvecd` — the server.
- `build/bin/nvecd-cli` — an interactive and one-shot client for the TCP protocol.
- `build/lib/libnvecdclient.so` on Linux, `build/lib/libnvecdclient.dylib` on macOS — the shared client library, described in [Client Library](./client-library.md).

## Installing

### To the default prefix

```bash
make
sudo make install
```

The default prefix is `/usr/local`. Installed files:

| Path | Contents |
|---|---|
| `bin/nvecd`, `bin/nvecd-cli` | The server and the CLI |
| `lib/libnvecdclient.*` | The shared client library |
| `include/nvecd/` | `nvecdclient.h`, `nvecdclient_c.h`, and `client/error.h`, `client/export.h`, `utils/expected.h` |
| `lib/cmake/nvecd/` | The CMake package, exporting the `nvecd::client` target |
| `lib/pkgconfig/nvecdclient.pc` | The pkg-config file for the client library |
| `etc/nvecd/config.yaml.example` | The annotated example configuration, installed as a sample |
| `etc/nvecd/config-schema.json` | The schema the server validates configuration against |
| `share/doc/nvecd/` | `README.md` and the `docs/` tree (`en`, `ja` and `images`), laid out so the relative links resolve |

The server does not search for a configuration file. Started with no path it runs on the built-in defaults, which accept local clients only (`network.allow_cidrs` defaults to `127.0.0.1/32`). Installation never creates or removes `/etc/nvecd/config.yaml`, so an edited configuration survives reinstalling and uninstalling. Copy the sample into place, edit the copy and start the server with `-c /etc/nvecd/config.yaml`:

```bash
sudo mkdir -p /etc/nvecd
sudo cp /usr/local/etc/nvecd/config.yaml.example /etc/nvecd/config.yaml
```

A CMake project consumes the installed client library with:

```cmake
find_package(nvecd 0.8 CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE nvecd::client)
```

On Linux, run `sudo ldconfig` after installing so the dynamic linker finds `libnvecdclient.so` under `/usr/local/lib`. The library's install name is `@rpath`-relative on macOS, so a program linked by hand (not through the CMake target) must add `-Wl,-rpath,/usr/local/lib` to its link command to load it; [Client Library](./client-library.md) shows the commands.

### To another prefix

```bash
make PREFIX=/opt/nvecd install
```

Or, driving CMake directly:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/nvecd
cmake --build build --parallel
sudo cmake --install build
```

The `Makefile` passes `PREFIX` to the configure step as `CMAKE_INSTALL_PREFIX`, so setting it on the `install` line reconfigures the tree.

### Uninstalling

```bash
sudo make uninstall
```

which drives the CMake target directly:

```bash
sudo cmake --build build --target nvecd-uninstall
```

Removal reads `install_manifest.txt` from the build directory, so it removes exactly what that build installed. A build tree that has been cleaned cannot uninstall a previous installation.

## Verifying the installation

```bash
nvecd --version
nvecd --help
```

The first prints the binary's version followed by a one-line description; the second prints the accepted options.

Validate a configuration file without starting the server:

```bash
nvecd --config-test -c /etc/nvecd/config.yaml
```

The exit status is zero when the file parses and validates. On success it prints `Configuration file is valid`, a blank line and the full configuration as `CONFIG SHOW` prints it (secrets shown as `***`), which is the fastest way to confirm that an edit took effect. A file that fails to load or validate exits with status 1.

## Running the server

The server takes the configuration file as `-c`/`--config`/`--config=<file>`, or as a bare positional argument:

```bash
nvecd -c /etc/nvecd/config.yaml
```

| Option | Meaning |
|---|---|
| `-c <file>`, `--config <file>`, `--config=<file>` | Path to the configuration file |
| `-t`, `--config-test` | Validate the file, print the configuration and exit |
| `--standby` | Start as a replica with no source (see [Replication](./replication.md)) |
| `-h`, `--help` | Print usage and exit |
| `-v`, `--version` | Print version information and exit |

Started with no configuration file, the server runs on the compiled-in defaults. `network.allow_cidrs` defaults to `127.0.0.1/32` with or without a file, so a server started by accident is not reachable from the network, and a server in a container or a client on another host reaches it only after `network.allow_cidrs` lists that client's range. See [Configuration](./configuration.md) for the full set.

A usage error (an unknown option, a missing path, a second configuration file) prints `nvecd: <reason> (see nvecd --help)` to stderr and exits with status 2. Any failure while the server starts prints `Error: <message>` to stderr and exits with status 1.

Two settings may come from the environment, so that a secret need not sit in the configuration file: `NVECD_SECURITY_REQUIREPASS` overrides `security.requirepass` and `NVECD_REPLICATION_PASSWORD` overrides `replication.password`. An unset or empty variable leaves the file value in force, and the startup log names the variable, never its value. Every other option is set in the configuration file. `SIGINT` and `SIGTERM` request a graceful shutdown. There is no reload signal — a configuration change that is not one of the runtime-settable variables takes a restart.

### Authenticating the CLI

When `security.requirepass` is set, `nvecd-cli` needs the password, and both ways of supplying it keep it out of the process argument list, where any user on the machine could read it.

```bash
chmod 600 /path/to/nvecd-password
nvecd-cli --password-file /path/to/nvecd-password INFO
```

The password file must be a regular file owned by the user running the CLI, with no group or other permissions; the CLI refuses it otherwise, and refuses to follow a symlink to it.

`--password-env` names the variable to read; it does not read a fixed variable name.

```bash
export NVECD_PASSWORD='replace-me'
nvecd-cli --password-env NVECD_PASSWORD INFO
```

The two are mutually exclusive. A password containing a carriage return or newline is rejected, since neither can survive the line-oriented protocol.

## Running under systemd

The server runs in the foreground and stops on `SIGTERM`, so a plain service unit is enough. The repository ships it as `support/systemd/nvecd.service`; copy it to `/etc/systemd/system/` and adjust the paths.

```text
[Unit]
Description=nvecd vector search engine
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=nvecd
Group=nvecd
ExecStart=/usr/local/bin/nvecd -c /etc/nvecd/config.yaml
Restart=on-failure
RestartSec=5

NoNewPrivileges=true
PrivateTmp=true
ProtectSystem=strict
ProtectHome=true
ReadWritePaths=/var/lib/nvecd

[Install]
WantedBy=multi-user.target
```

The packaged unit uses `/usr/bin/nvecd` in `ExecStart`.

`ReadWritePaths` has to cover `snapshot.dir` and, when the write-ahead log is enabled, `wal.dir`. The server creates both at startup, but with `ProtectSystem=strict` and those paths missing it cannot, and it exits with `Error: snapshot.dir <path>: Read-only file system` or the same for `wal.dir`.

To keep the passwords out of the configuration file, add `Environment=` lines, or point `EnvironmentFile=` at a file readable by root only, with `NVECD_SECURITY_REQUIREPASS` and `NVECD_REPLICATION_PASSWORD`.

Set `logging.file` to an empty string to keep logs on stdout, where the journal collects them, and `logging.json` to `true` for a machine-readable format.

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now nvecd
journalctl -u nvecd -f
```

## File permissions and a dedicated user

Run the server as an unprivileged account that owns only its data:

```bash
sudo useradd --system --shell /usr/sbin/nologin --home-dir /var/lib/nvecd nvecd
sudo mkdir -p /var/lib/nvecd/snapshots /var/lib/nvecd/wal
sudo chown -R nvecd:nvecd /var/lib/nvecd
sudo chmod 700 /var/lib/nvecd/snapshots /var/lib/nvecd/wal
```

The configuration file holds `security.requirepass` in cleartext, so it should be readable by the service account and nobody else:

```bash
sudo chown root:nvecd /etc/nvecd/config.yaml
sudo chmod 640 /etc/nvecd/config.yaml
```

The server writes snapshots and write-ahead log segments under its own account, and a snapshot taken in `fork` mode is written by a forked child, so both directories must stay writable for the account for the lifetime of the process, not only at startup.

## Troubleshooting

**The first configure fails while fetching a dependency.** `FetchContent` clones each pinned dependency at configure time. Behind a proxy or without outbound network access the configure step fails before any compilation starts. Configure once on a machine with access, or make the Git remotes reachable.

**Configure fails looking for a Python interpreter.** The test tree requires one, and tests are on by default. Install Python 3, or configure with `-DBUILD_TESTS=OFF` if the tests are not wanted.

**The binary dies with an illegal instruction on another machine.** A build without `NVECD_PORTABLE_BUILD` is compiled with `-march=native` for the build host. Rebuild with `-DNVECD_PORTABLE_BUILD=ON`.

**`nvecd-cli` has no tab completion.** `readline` was not found when the CLI was configured. Install it and re-run the configure step; the search result is cached, so a rebuild alone does not pick it up.

**The server exits reporting that it cannot bind.** Another process holds the port. A TCP or replication listener that cannot bind stops startup. An HTTP listener or a Unix socket that cannot bind is logged as `listener_start_failed` and the server keeps running on the listeners that started, so look for that line when the HTTP port does not answer. Check the port with `lsof -i :11017`, then either stop the other process or change `api.tcp.port`, `api.http.port` or `replication.listen.port`.

**The server starts but refuses every connection.** `network.allow_cidrs` defaults to `127.0.0.1/32` and an explicit empty list denies everything. A client on another host, or outside the container the server runs in, needs its network listed explicitly, and `api.tcp.bind` and `api.http.bind` must be an address it can reach.

**Snapshot or write-ahead log writes fail with a permission error.** The directories named by `snapshot.dir` and `wal.dir` must be owned by the account the server runs as and not writable by group or others (see [Persistence](./persistence.md)). The server creates a missing `snapshot.dir`, and `wal.dir` when the write-ahead log is enabled, with their parents and mode `0700`, and it cannot create either where it lacks permission; startup then stops with `Error: <key> <path>: Permission denied`.
