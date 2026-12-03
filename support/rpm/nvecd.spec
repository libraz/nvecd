%{!?nvecd_version: %global nvecd_version 0.0.0}

Name:           nvecd
Version:        %{nvecd_version}
Release:        1%{?dist}
Summary:        In-memory vector search engine with event-based co-occurrence tracking

License:        MIT
URL:            https://github.com/libraz/nvecd
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  gcc-c++
BuildRequires:  cmake
BuildRequires:  make
BuildRequires:  git
BuildRequires:  zlib-devel
BuildRequires:  readline-devel
BuildRequires:  systemd-rpm-macros

# Shared library dependencies are detected from the ELF binaries.
Requires(pre):  shadow-utils

%description
nvecd is an in-memory vector search engine that tracks event-based item
co-occurrence and fuses it with vector similarity. It serves a line-based TCP
protocol and an HTTP API, persists through a write-ahead log and snapshots,
and supports primary/replica replication.

This package holds the server (nvecd), the command-line client (nvecd-cli)
and a systemd unit. The service is neither enabled nor started on install.

%prep
%autosetup

%build
# The tarball has no .git, so CMake would otherwise fall back to its built-in version.
test -n "${NVECD_VERSION:-}" || { echo "NVECD_VERSION must be set" >&2; exit 1; }
test "${NVECD_VERSION}" = "%{version}" || { echo "NVECD_VERSION ${NVECD_VERSION} does not match %{version}" >&2; exit 1; }
%cmake -DCMAKE_BUILD_TYPE=Release \
       -DBUILD_TESTS=OFF \
       -DBUILD_SHARED_LIBS=OFF \
       -DNVECD_PORTABLE_BUILD=ON
%cmake_build

%install
%cmake_install

install -d %{buildroot}%{_sysconfdir}/%{name}
mv %{buildroot}%{_prefix}/etc/%{name}/config.yaml.example %{buildroot}%{_sysconfdir}/%{name}/
mv %{buildroot}%{_prefix}/etc/%{name}/config-schema.json %{buildroot}%{_sysconfdir}/%{name}/

# Only the server and the CLI ship; the client library and its development files do not.
rm -rf %{buildroot}%{_prefix}/etc
rm -rf %{buildroot}%{_includedir}
rm -rf %{buildroot}%{_prefix}/lib*/cmake
rm -rf %{buildroot}%{_prefix}/lib*/pkgconfig
rm -rf %{buildroot}%{_datadir}/doc/%{name}
find %{buildroot} -name '*.a' -delete
find %{buildroot} -name 'libnvecdclient.so*' -delete

# The unit is generated from the source tree's copy with the packaged binary path.
install -d %{buildroot}%{_unitdir}
sed 's|/usr/local/bin|/usr/bin|' support/systemd/nvecd.service > %{buildroot}%{_unitdir}/%{name}.service
grep -q '/usr/bin/nvecd' %{buildroot}%{_unitdir}/%{name}.service
if grep -q '/usr/local' %{buildroot}%{_unitdir}/%{name}.service; then
    echo "generated unit still refers to /usr/local" >&2
    exit 1
fi

install -d %{buildroot}%{_sharedstatedir}/%{name}/snapshots
install -d %{buildroot}%{_sharedstatedir}/%{name}/wal

%pre
getent group nvecd >/dev/null || groupadd -r nvecd
getent passwd nvecd >/dev/null || \
    useradd -r -g nvecd -d %{_sharedstatedir}/%{name} -s %{_sbindir}/nologin \
    -c "nvecd service user" nvecd
exit 0

%preun
%systemd_preun %{name}.service

%postun
# No restart on upgrade: the service restarts only when the operator restarts it.
%systemd_postun %{name}.service

%files
%license LICENSE
%doc README.md
%{_bindir}/nvecd
%{_bindir}/nvecd-cli
%{_unitdir}/%{name}.service
%dir %{_sysconfdir}/%{name}
%config %{_sysconfdir}/%{name}/config.yaml.example
%config %{_sysconfdir}/%{name}/config-schema.json
%dir %attr(0750,nvecd,nvecd) %{_sharedstatedir}/%{name}
%dir %attr(0700,nvecd,nvecd) %{_sharedstatedir}/%{name}/snapshots
%dir %attr(0700,nvecd,nvecd) %{_sharedstatedir}/%{name}/wal
