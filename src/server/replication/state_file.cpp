#include "server/replication/state_file.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstring>
#include <mutex>

#include "storage/fd_io.h"
#include "storage/snapshot_format_v1.h"

namespace nvecd::server::replication {

namespace {

constexpr char kMagic[4] = {'N', 'R', 'S', 'T'};
constexpr uint16_t kStateVersion = 1;
constexpr size_t kFileHeaderSize = 14;  // magic(4) + version(2) + body_len(4) + crc32(4)
constexpr uint8_t kFlagSyncPending = 0x01;
constexpr uint8_t kFlagDiscardPending = 0x02;
constexpr size_t kMaxHostBytes = 255;
constexpr const char* kTempFileName = "replication.state.tmp";

std::string StatePath(const std::string& dir) {
  return dir + "/" + kStateFileName;
}

void PutU16(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back(static_cast<uint8_t>(v));
  out.push_back(static_cast<uint8_t>(v >> 8));
}

void PutU32(std::vector<uint8_t>& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  }
}

void PutU64(std::vector<uint8_t>& out, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  }
}

void PutHost(std::vector<uint8_t>& out, const std::string& host) {
  out.push_back(static_cast<uint8_t>(host.size()));
  out.insert(out.end(), host.begin(), host.end());
}

std::vector<uint8_t> Serialize(const ReplicationState& state) {
  std::vector<uint8_t> body;
  body.push_back(state.role == Role::kReplica ? 1 : 0);
  uint8_t flags = 0;
  if (state.sync_pending) {
    flags |= kFlagSyncPending;
  }
  if (state.discard_pending) {
    flags |= kFlagDiscardPending;
  }
  body.push_back(flags);
  PutHost(body, state.source_host);
  PutU16(body, state.source_port);
  PutHost(body, state.handover_host);
  PutU16(body, state.handover_port);
  body.push_back(static_cast<uint8_t>(state.lineage.size()));
  for (const auto& entry : state.lineage) {
    body.insert(body.end(), entry.history_id.begin(), entry.history_id.end());
    PutU64(body, entry.first_seq);
  }

  std::vector<uint8_t> file(kMagic, kMagic + sizeof(kMagic));
  PutU16(file, kStateVersion);
  PutU32(file, static_cast<uint32_t>(body.size()));
  PutU32(file, storage::snapshot_v1::CalculateCRC32(body.data(), body.size()));
  file.insert(file.end(), body.begin(), body.end());
  return file;
}

/// Bounds-checked body reader; an overrun latches ok_ to false.
class BodyReader {
 public:
  BodyReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

  bool ok() const { return ok_; }
  size_t remaining() const { return size_ - pos_; }

  uint8_t U8() { return static_cast<uint8_t>(Get(1)); }
  uint16_t U16() { return static_cast<uint16_t>(Get(2)); }
  uint64_t U64() { return Get(8); }

  std::string Host() {
    const size_t n = U8();
    std::string s;
    if (ok_ && remaining() >= n) {
      s.assign(reinterpret_cast<const char*>(data_ + pos_), n);
      pos_ += n;
    } else {
      ok_ = false;
    }
    return s;
  }

  std::array<uint8_t, 16> Id() {
    std::array<uint8_t, 16> id{};
    if (ok_ && remaining() >= id.size()) {
      std::memcpy(id.data(), data_ + pos_, id.size());
      pos_ += id.size();
    } else {
      ok_ = false;
    }
    return id;
  }

 private:
  uint64_t Get(size_t n) {
    if (!ok_ || remaining() < n) {
      ok_ = false;
      return 0;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) {
      v |= static_cast<uint64_t>(data_[pos_ + i]) << (8 * i);
    }
    pos_ += n;
    return v;
  }

  const uint8_t* data_;
  size_t size_;
  size_t pos_ = 0;
  bool ok_ = true;
};

utils::Unexpected<utils::Error> Corrupt(const std::string& path, const char* why) {
  return utils::MakeUnexpected(
      utils::MakeError(utils::ErrorCode::kReplicationStateCorrupt, std::string(why) + ": " + path));
}

bool ParseBody(const uint8_t* data, size_t size, ReplicationState& state) {
  BodyReader r(data, size);
  const uint8_t role = r.U8();
  const uint8_t flags = r.U8();
  state.source_host = r.Host();
  state.source_port = r.U16();
  state.handover_host = r.Host();
  state.handover_port = r.U16();
  const uint8_t count = r.U8();
  if (!r.ok() || role > 1 || (flags & ~(kFlagSyncPending | kFlagDiscardPending)) != 0 || count > kMaxLineageEntries) {
    return false;
  }
  state.role = role == 1 ? Role::kReplica : Role::kPrimary;
  state.sync_pending = (flags & kFlagSyncPending) != 0;
  state.discard_pending = (flags & kFlagDiscardPending) != 0;
  state.lineage.clear();
  for (uint8_t i = 0; i < count; ++i) {
    LineageEntry entry{};
    entry.history_id = r.Id();
    entry.first_seq = r.U64();
    const uint64_t prev = state.lineage.empty() ? 0 : state.lineage.back().first_seq;
    if (!r.ok() || entry.first_seq == 0 || entry.first_seq < prev) {
      return false;
    }
    state.lineage.push_back(entry);
  }
  return r.ok() && r.remaining() == 0;
}

utils::Expected<void, utils::Error> WriteFailure(const std::string& what) {
  return utils::MakeUnexpected(
      utils::MakeError(utils::ErrorCode::kStorageWriteError, "Failed to " + what + ": " + std::strerror(errno)));
}

}  // namespace

struct StateStore::Impl {
  mutable std::mutex mutex;
  ReplicationState state;
  std::string dir;
  bool exists = false;
  bool persistent = true;
};

StateStore::StateStore(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
StateStore::StateStore(StateStore&&) noexcept = default;
StateStore& StateStore::operator=(StateStore&&) noexcept = default;
StateStore::~StateStore() = default;

utils::Expected<StateStore, utils::Error> StateStore::Open(const std::string& wal_dir) {
  const std::string path = StatePath(wal_dir);
  auto impl = std::make_unique<Impl>();
  impl->dir = wal_dir;

  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT) {
      return StateStore(std::move(impl));
    }
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kStorageReadError, "Failed to open replication state " + path + ": " + std::strerror(errno)));
  }

  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    const int saved = errno;
    ::close(fd);
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kStorageReadError, "Failed to stat replication state " + path + ": " + std::strerror(saved)));
  }
  std::vector<uint8_t> file(static_cast<size_t>(st.st_size));
  const bool read_ok = file.empty() || storage::fd_io::ReadAll(fd, file.data(), file.size());
  ::close(fd);
  if (!read_ok) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kStorageReadError, "Failed to read replication state " + path));
  }

  if (file.size() < kFileHeaderSize || std::memcmp(file.data(), kMagic, sizeof(kMagic)) != 0) {
    return Corrupt(path, "Bad replication state magic");
  }
  const uint16_t version = static_cast<uint16_t>(file[4] | (file[5] << 8));
  if (version != kStateVersion) {
    return Corrupt(path, "Unknown replication state version");
  }
  const uint32_t body_len = storage::fd_io::ReadU32(file.data() + 6);
  const uint32_t crc = storage::fd_io::ReadU32(file.data() + 10);
  if (body_len != file.size() - kFileHeaderSize) {
    return Corrupt(path, "Replication state length mismatch");
  }
  const uint8_t* body = file.data() + kFileHeaderSize;
  if (storage::snapshot_v1::CalculateCRC32(body, body_len) != crc) {
    return Corrupt(path, "Replication state CRC mismatch");
  }
  if (!ParseBody(body, body_len, impl->state)) {
    return Corrupt(path, "Malformed replication state body");
  }
  impl->exists = true;
  return StateStore(std::move(impl));
}

utils::Expected<StateStore, utils::Error> StateStore::OpenStandby(const std::string& wal_dir) {
  ReplicationState base;
  auto opened = Open(wal_dir);
  if (opened) {
    base = opened->Get();
  } else if (opened.error().code() == utils::ErrorCode::kReplicationStateCorrupt) {
    base.sync_pending = true;
  } else {
    return utils::MakeUnexpected(opened.error());
  }

  auto impl = std::make_unique<Impl>();
  impl->dir = wal_dir;
  if (opened) {
    impl->exists = opened->exists();
  }
  StateStore store(std::move(impl));
  auto written = store.Update([&base](ReplicationState& s) {
    s = base;
    s.role = Role::kReplica;
    s.source_host.clear();
    s.source_port = 0;
    s.handover_host.clear();
    s.handover_port = 0;
    s.discard_pending = false;
  });
  if (!written) {
    return utils::MakeUnexpected(written.error());
  }
  return store;
}

bool StateStore::exists() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->exists;
}

void StateStore::HoldInMemory() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  assert(!impl_->exists);
  impl_->persistent = false;
}

void StateStore::PersistFromNow() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->persistent = true;
}

bool StateStore::persistent() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->persistent;
}

ReplicationState StateStore::Get() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->state;
}

utils::Expected<void, utils::Error> StateStore::Update(const std::function<void(ReplicationState&)>& mutate) {
  std::lock_guard<std::mutex> lock(impl_->mutex);

  ReplicationState next = impl_->state;
  mutate(next);
  if (next.source_host.size() > kMaxHostBytes || next.handover_host.size() > kMaxHostBytes) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInvalidArgument, "Replication host exceeds 255 bytes"));
  }
  for (size_t i = 0; i < next.lineage.size(); ++i) {
    if (next.lineage[i].first_seq == 0 || (i > 0 && next.lineage[i].first_seq < next.lineage[i - 1].first_seq)) {
      return utils::MakeUnexpected(utils::MakeError(
          utils::ErrorCode::kInvalidArgument, "Replication lineage first_seq must be non-zero and non-decreasing"));
    }
  }
  if (next.lineage.size() > kMaxLineageEntries) {
    next.lineage.erase(next.lineage.begin(),
                       next.lineage.begin() + static_cast<std::ptrdiff_t>(next.lineage.size() - kMaxLineageEntries));
  }

  if (!impl_->persistent) {
    impl_->state = std::move(next);
    return {};
  }

  const std::vector<uint8_t> bytes = Serialize(next);
  const std::string tmp_path = impl_->dir + "/" + kTempFileName;
  const std::string path = StatePath(impl_->dir);

  const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    return WriteFailure("create " + tmp_path);
  }
  if (!storage::fd_io::WriteAll(fd, bytes.data(), bytes.size()) || ::fsync(fd) != 0) {
    const int saved = errno;
    ::close(fd);
    ::unlink(tmp_path.c_str());
    errno = saved;
    return WriteFailure("write " + tmp_path);
  }
  if (::close(fd) != 0) {
    const int saved = errno;
    ::unlink(tmp_path.c_str());
    errno = saved;
    return WriteFailure("close " + tmp_path);
  }
  if (::rename(tmp_path.c_str(), path.c_str()) != 0) {
    const int saved = errno;
    ::unlink(tmp_path.c_str());
    errno = saved;
    return WriteFailure("rename onto " + path);
  }
  // The file now holds the new state, so memory follows it even if the directory fsync fails.
  impl_->state = std::move(next);
  impl_->exists = true;
  if (!storage::fd_io::FsyncDirectory(impl_->dir)) {
    return WriteFailure("fsync directory " + impl_->dir);
  }
  return {};
}

}  // namespace nvecd::server::replication
