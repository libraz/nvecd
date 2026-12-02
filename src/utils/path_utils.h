/**
 * @file path_utils.h
 * @brief Path validation utilities for dump file operations
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "storage/snapshot_format.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "utils/wire_limits.h"

namespace nvecd::utils {

/** Reject replaceable non-sticky ancestors on the way to a storage directory. */
inline Expected<void, Error> ValidateSecureDirectoryAncestors(const std::filesystem::path& directory) {
#ifndef _WIN32
  std::error_code error;
  const auto canonical = std::filesystem::canonical(directory, error);
  if (error) {
    return MakeUnexpected(
        MakeError(ErrorCode::kPermissionDenied, "Cannot resolve directory ancestors: " + directory.string()));
  }
  std::filesystem::path current = canonical.root_path();
  for (const auto& component : canonical.relative_path()) {
    current /= component;
    struct stat info {};
    if (::lstat(current.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
      return MakeUnexpected(MakeError(ErrorCode::kPermissionDenied, "Invalid directory ancestor: " + current.string()));
    }
    const bool shared_writable = (info.st_mode & (S_IWGRP | S_IWOTH)) != 0;
    const bool sticky = (info.st_mode & S_ISVTX) != 0;
    if (shared_writable && !sticky) {
      return MakeUnexpected(MakeError(ErrorCode::kPermissionDenied,
                                      "Directory ancestor is replaceable by another user: " + current.string()));
    }
  }
#else
  (void)directory;
#endif
  return {};
}

/**
 * @brief Require a directory owned by the service and not writable by others.
 *
 * Persistent snapshots and WALs are written with privileged service access.
 * Rejecting a shared writable directory prevents path replacement attacks
 * between path validation and the atomic rename step.
 */
inline Expected<void, Error> ValidatePrivateDirectory(const std::filesystem::path& directory) {
#ifndef _WIN32
  auto ancestors_valid = ValidateSecureDirectoryAncestors(directory);
  if (!ancestors_valid) {
    return ancestors_valid;
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX open requires mode only with O_CREAT.
  const int directory_fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
  if (directory_fd < 0) {
    return MakeUnexpected(
        MakeError(ErrorCode::kPermissionDenied, "Cannot securely open storage directory: " + directory.string()));
  }
  struct stat info {};
  if (::fstat(directory_fd, &info) != 0) {
    ::close(directory_fd);
    return MakeUnexpected(
        MakeError(ErrorCode::kPermissionDenied, "Cannot inspect storage directory: " + directory.string()));
  }
  ::close(directory_fd);
  if (!S_ISDIR(info.st_mode)) {
    return MakeUnexpected(
        MakeError(ErrorCode::kInvalidArgument, "Storage path is not a directory: " + directory.string()));
  }
  if (info.st_uid != ::geteuid()) {
    return MakeUnexpected(MakeError(ErrorCode::kPermissionDenied,
                                    "Storage directory must be owned by the service user: " + directory.string()));
  }
  if ((info.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
    return MakeUnexpected(
        MakeError(ErrorCode::kPermissionDenied,
                  "Storage directory must not be writable by group or others: " + directory.string()));
  }
#else
  (void)directory;
#endif
  return {};
}

/**
 * @brief Create a storage directory and prove it is writable.
 *
 * Missing components, parents included, are created with mode 0700; existing
 * directories keep their mode. Writability is checked with a probe file in the
 * leaf, removed again.
 *
 * @param key Configuration key naming the directory (used in the error text)
 * @param directory Directory as configured
 * @return Success, or kStorageWriteError "<key> <directory>: <strerror>"
 */
inline Expected<void, Error> EnsurePrivateDirectory(std::string_view key, const std::filesystem::path& directory) {
  const auto failure = [&](int error_number) {
    return MakeUnexpected(MakeError(ErrorCode::kStorageWriteError,
                                    std::string(key) + " " + directory.string() + ": " + std::strerror(error_number)));
  };
#ifndef _WIN32
  std::filesystem::path current;
  for (const auto& component : directory) {
    current /= component;
    if (component.empty() || component == "/" || component == "." || component == "..") {
      continue;
    }
    if (::mkdir(current.c_str(), S_IRWXU) == 0) {
      continue;
    }
    const int mkdir_error = errno;
    struct stat info {};
    if (mkdir_error != EEXIST) {
      return failure(mkdir_error);
    }
    if (::stat(current.c_str(), &info) != 0) {
      return failure(errno);
    }
    if (!S_ISDIR(info.st_mode)) {
      return failure(ENOTDIR);
    }
  }
  static std::atomic<uint64_t> probe_counter{0};
  const auto probe = directory / (".nvecd-probe." + std::to_string(::getpid()) + "." +
                                  std::to_string(probe_counter.fetch_add(1, std::memory_order_relaxed)));
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX open requires mode with O_CREAT.
  const int probe_fd = ::open(probe.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, S_IRUSR | S_IWUSR);
  if (probe_fd < 0) {
    return failure(errno);
  }
  ::close(probe_fd);
  ::unlink(probe.c_str());
#else
  std::error_code error;
  std::filesystem::create_directories(directory, error);
  if (error) {
    return failure(error.value());
  }
#endif
  return {};
}

/**
 * @brief Resolve a storage filepath through a private canonical parent directory.
 *
 * The returned path no longer contains a parent-directory symlink. Callers
 * must use this returned path for both temporary-file creation and rename so
 * that validation cannot be invalidated by replacing an input-path symlink.
 */
inline Expected<std::filesystem::path, Error> ResolvePrivateStoragePath(const std::filesystem::path& filepath) {
  const auto parent = filepath.parent_path().empty() ? std::filesystem::path(".") : filepath.parent_path();
  std::error_code error;
  const auto canonical_parent = std::filesystem::canonical(parent, error);
  if (error) {
    return MakeUnexpected(MakeError(ErrorCode::kInvalidArgument,
                                    "Invalid storage directory: " + parent.string() + ": " + error.message()));
  }
  auto directory_valid = ValidatePrivateDirectory(canonical_parent);
  if (!directory_valid) {
    return MakeUnexpected(directory_valid.error());
  }
  if (filepath.filename().empty() || filepath.filename() == "." || filepath.filename() == "..") {
    return MakeUnexpected(MakeError(ErrorCode::kInvalidArgument, "Storage path must name a file"));
  }
  return canonical_parent / filepath.filename();
}

#ifndef _WIN32

/** A close-on-destruction descriptor for a securely opened regular file. */
class SecureFileDescriptor {
 public:
  SecureFileDescriptor() = default;
  explicit SecureFileDescriptor(int fd) : fd_(fd) {}
  ~SecureFileDescriptor() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  SecureFileDescriptor(const SecureFileDescriptor&) = delete;
  SecureFileDescriptor& operator=(const SecureFileDescriptor&) = delete;
  SecureFileDescriptor(SecureFileDescriptor&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  SecureFileDescriptor& operator=(SecureFileDescriptor&& other) noexcept {
    if (this != &other) {
      if (fd_ >= 0) {
        ::close(fd_);
      }
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }

  [[nodiscard]] int Get() const { return fd_; }
  [[nodiscard]] std::string StreamPath() const { return "/dev/fd/" + std::to_string(fd_); }

 private:
  int fd_ = -1;
};

/** A private temporary file whose directory entry is removed unless published. */
class SecureTemporaryFile {
 public:
  SecureTemporaryFile() = default;
  SecureTemporaryFile(int fd, int directory_fd, std::string filename)
      : fd_(fd), directory_fd_(directory_fd), filename_(std::move(filename)) {}
  ~SecureTemporaryFile() {
    if (!published_ && directory_fd_ >= 0 && !filename_.empty()) {
      ::unlinkat(directory_fd_, filename_.c_str(), 0);
    }
    if (fd_ >= 0) {
      ::close(fd_);
    }
    if (directory_fd_ >= 0) {
      ::close(directory_fd_);
    }
  }

  SecureTemporaryFile(const SecureTemporaryFile&) = delete;
  SecureTemporaryFile& operator=(const SecureTemporaryFile&) = delete;
  SecureTemporaryFile(SecureTemporaryFile&& other) noexcept
      : fd_(std::exchange(other.fd_, -1)),
        directory_fd_(std::exchange(other.directory_fd_, -1)),
        filename_(std::move(other.filename_)),
        published_(std::exchange(other.published_, true)) {}
  SecureTemporaryFile& operator=(SecureTemporaryFile&& other) noexcept {
    if (this != &other) {
      if (!published_ && directory_fd_ >= 0 && !filename_.empty()) {
        ::unlinkat(directory_fd_, filename_.c_str(), 0);
      }
      if (fd_ >= 0) {
        ::close(fd_);
      }
      if (directory_fd_ >= 0) {
        ::close(directory_fd_);
      }
      fd_ = std::exchange(other.fd_, -1);
      directory_fd_ = std::exchange(other.directory_fd_, -1);
      filename_ = std::move(other.filename_);
      published_ = std::exchange(other.published_, true);
    }
    return *this;
  }

  [[nodiscard]] int Get() const { return fd_; }
  [[nodiscard]] const std::string& Filename() const { return filename_; }
  [[nodiscard]] std::string StreamPath() const { return "/dev/fd/" + std::to_string(fd_); }
  void MarkPublished() { published_ = true; }

 private:
  int fd_ = -1;
  int directory_fd_ = -1;
  std::string filename_;
  bool published_ = false;
};

/**
 * An opened private parent directory plus a single leaf name.
 *
 * All file operations remain relative to directory_fd_, so renaming or
 * replacing an ancestor after validation cannot redirect an operation.
 */
class PrivateStorageTarget {
 public:
  PrivateStorageTarget() = default;
  ~PrivateStorageTarget() {
    if (directory_fd_ >= 0) {
      ::close(directory_fd_);
    }
  }

  PrivateStorageTarget(const PrivateStorageTarget&) = delete;
  PrivateStorageTarget& operator=(const PrivateStorageTarget&) = delete;
  PrivateStorageTarget(PrivateStorageTarget&& other) noexcept
      : directory_fd_(std::exchange(other.directory_fd_, -1)),
        filename_(std::move(other.filename_)),
        display_path_(std::move(other.display_path_)) {}
  PrivateStorageTarget& operator=(PrivateStorageTarget&& other) noexcept {
    if (this != &other) {
      if (directory_fd_ >= 0) {
        ::close(directory_fd_);
      }
      directory_fd_ = std::exchange(other.directory_fd_, -1);
      filename_ = std::move(other.filename_);
      display_path_ = std::move(other.display_path_);
    }
    return *this;
  }

  static Expected<PrivateStorageTarget, Error> Open(const std::filesystem::path& filepath) {
    auto resolved = ResolvePrivateStoragePath(filepath);
    if (!resolved) {
      return MakeUnexpected(resolved.error());
    }
    const auto parent = resolved->parent_path();
    const int fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
      return MakeUnexpected(MakeError(ErrorCode::kPermissionDenied,
                                      "Cannot securely open storage directory: " + std::string(std::strerror(errno))));
    }

    struct stat opened {};
    struct stat named {};
    if (::fstat(fd, &opened) != 0 || ::lstat(parent.c_str(), &named) != 0 || !S_ISDIR(opened.st_mode) ||
        opened.st_uid != ::geteuid() || (opened.st_mode & (S_IWGRP | S_IWOTH)) != 0 || opened.st_dev != named.st_dev ||
        opened.st_ino != named.st_ino) {
      ::close(fd);
      return MakeUnexpected(
          MakeError(ErrorCode::kPermissionDenied, "Storage directory changed during secure open: " + parent.string()));
    }
    return PrivateStorageTarget(fd, resolved->filename().string(), resolved->string());
  }

  Expected<SecureFileDescriptor, Error> OpenRegularFileReadOnly() const {
    const int fd = ::openat(directory_fd_, filename_.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
      const int open_errno = errno;
      const std::string message = "Failed to securely open storage file: " + std::string(std::strerror(open_errno));
      if (open_errno == ENOENT) {
        return MakeUnexpected(MakeError(ErrorCode::kStorageFileNotFound, message));
      }
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpReadError, message));
    }
    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() ||
        (info.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
      ::close(fd);
      return MakeUnexpected(
          MakeError(ErrorCode::kPermissionDenied, "Storage file is not a private service-owned regular file"));
    }
    return SecureFileDescriptor(fd);
  }

  Expected<SecureTemporaryFile, Error> CreateTemporaryFile() const {
    static std::atomic<uint64_t> counter{0};
    for (size_t attempt = 0; attempt < 128; ++attempt) {
      const std::string temporary_name = "." + filename_ + ".tmp." + std::to_string(::getpid()) + "." +
                                         std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
      const int fd = ::openat(directory_fd_, temporary_name.c_str(), O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC,
                              S_IRUSR | S_IWUSR);
      if (fd < 0) {
        if (errno == EEXIST) {
          continue;
        }
        return MakeUnexpected(
            MakeError(ErrorCode::kStorageDumpWriteError,
                      "Failed to securely create snapshot temporary file: " + std::string(std::strerror(errno))));
      }
      struct stat info {};
      if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() ||
          (info.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        ::close(fd);
        ::unlinkat(directory_fd_, temporary_name.c_str(), 0);
        return MakeUnexpected(
            MakeError(ErrorCode::kPermissionDenied, "Snapshot temporary file failed opened-inode validation"));
      }
      const int cleanup_directory_fd = ::dup(directory_fd_);
      if (cleanup_directory_fd < 0) {
        const int saved_errno = errno;
        ::close(fd);
        ::unlinkat(directory_fd_, temporary_name.c_str(), 0);
        return MakeUnexpected(
            MakeError(ErrorCode::kStorageDumpWriteError,
                      "Failed to retain snapshot directory descriptor: " + std::string(std::strerror(saved_errno))));
      }
      return SecureTemporaryFile(fd, cleanup_directory_fd, temporary_name);
    }
    return MakeUnexpected(
        MakeError(ErrorCode::kStorageDumpWriteError, "Could not allocate a unique snapshot temporary filename"));
  }

  Expected<void, Error> Publish(SecureTemporaryFile& temporary_file) const {
    struct stat opened {};
    struct stat named {};
    if (::fstat(temporary_file.Get(), &opened) != 0 ||
        ::fstatat(directory_fd_, temporary_file.Filename().c_str(), &named, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISREG(named.st_mode) || opened.st_dev != named.st_dev || opened.st_ino != named.st_ino) {
      return MakeUnexpected(
          MakeError(ErrorCode::kStorageDumpWriteError, "Snapshot temporary file changed before publish"));
    }
    if (::renameat(directory_fd_, temporary_file.Filename().c_str(), directory_fd_, filename_.c_str()) != 0) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError,
                                      "Failed to publish snapshot: " + std::string(std::strerror(errno))));
    }
    temporary_file.MarkPublished();
    if (::fstatat(directory_fd_, filename_.c_str(), &named, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(named.st_mode) ||
        opened.st_dev != named.st_dev || opened.st_ino != named.st_ino) {
      return MakeUnexpected(
          MakeError(ErrorCode::kStorageDumpWriteError, "Published snapshot failed opened-inode validation"));
    }
    return {};
  }

  Expected<void, Error> FsyncDirectory() const {
    if (::fsync(directory_fd_) != 0) {
      return MakeUnexpected(MakeError(ErrorCode::kStorageDumpWriteError,
                                      "Failed to fsync snapshot directory: " + std::string(std::strerror(errno))));
    }
    return {};
  }

  [[nodiscard]] const std::string& DisplayPath() const { return display_path_; }

 private:
  PrivateStorageTarget(int directory_fd, std::string filename, std::string display_path)
      : directory_fd_(directory_fd), filename_(std::move(filename)), display_path_(std::move(display_path)) {}

  int directory_fd_ = -1;
  std::string filename_;
  std::string display_path_;
};

#endif

/// Whether @p path has a ".." component; a name that merely contains two dots does not.
inline bool HasParentComponent(const std::filesystem::path& path) {
  return std::any_of(path.begin(), path.end(), [](const std::filesystem::path& part) { return part == ".."; });
}

/// Whether canonical @p path names an entry strictly inside canonical @p root, never @p root itself.
inline bool IsStrictlyInside(const std::filesystem::path& path, const std::filesystem::path& root) {
  const auto rel = path.lexically_relative(root);
  return !rel.empty() && *rel.begin() != ".." && rel != ".";
}

/// What a validated dump path will be used for.
enum class DumpPathUse : uint8_t {
  kInspect,       ///< Read or inspect an existing file under any name
  kRecoveryBase,  ///< Written or checkpointed as a startup recovery base
};

/**
 * @brief Validate and canonicalize a dump file path
 *
 * If the filepath is not absolute, it is prepended with dump_dir.
 * The resulting path is canonicalized and checked for path traversal
 * (i.e., the canonical path must name an entry strictly inside the dump
 * directory, never the directory itself). Only a ".." component counts as
 * traversal; a name that merely contains two dots is accepted. A path
 * that becomes a recovery base must also carry an extension startup recovery
 * scans for; otherwise its WAL checkpoint would name a file recovery skips.
 *
 * @param filepath The raw file path (absolute or relative)
 * @param dump_dir The allowed dump directory
 * @param use What the caller will do with the path
 * @return The validated canonical path, or an error on failure
 */
inline Expected<std::string, Error> ValidateDumpPath(const std::string& filepath, const std::string& dump_dir,
                                                     DumpPathUse use = DumpPathUse::kInspect) {
  // An empty filepath names no file and must be refused on that ground alone.
  // Left to the checks below it would never be joined to dump_dir, and
  // weakly_canonical() resolves an empty path to the process working
  // directory, so containment would be decided against wherever the daemon was
  // started rather than against the input. A service run from its own data
  // directory would then resolve an empty path to the dump directory itself
  // and accept it.
  if (filepath.empty()) {
    return MakeUnexpected(MakeError(ErrorCode::kInvalidArgument, "Invalid filepath: must not be empty"));
  }

  // The resolved path is echoed into line-framed DUMP replies and must be
  // sendable back as one DUMP LOAD token.
  if (!IsSingleToken(filepath)) {
    return MakeUnexpected(
        MakeError(ErrorCode::kInvalidArgument, "Invalid filepath: must not contain whitespace or control characters"));
  }

  // Defense-in-depth: reject ".." components before canonicalization. A name
  // that merely contains two dots, such as "nightly..v2.dmp", is not one.
  if (HasParentComponent(filepath)) {
    return MakeUnexpected(MakeError(ErrorCode::kInvalidArgument, "Invalid filepath: path traversal detected"));
  }

  if (use == DumpPathUse::kRecoveryBase &&
      !storage::snapshot_format::IsRecoverableExtension(std::filesystem::path(filepath).extension().string())) {
    return MakeUnexpected(MakeError(
        ErrorCode::kInvalidArgument,
        "Invalid filepath: snapshot name must end in " + storage::snapshot_format::RecoverableExtensionList()));
  }

  std::string resolved = filepath;
  if (resolved[0] != '/') {
    resolved = dump_dir + "/" + resolved;
  }

  // Use non-throwing overloads to comply with Expected<T,Error> pattern
  std::error_code ec;

  // Use canonical() for dump_dir (must exist) to resolve symlinks
  std::filesystem::path dump_canonical = std::filesystem::canonical(dump_dir, ec);
  if (ec) {
    return MakeUnexpected(MakeError(ErrorCode::kInvalidArgument, "Invalid dump directory: " + ec.message()));
  }
  auto directory_valid = ValidatePrivateDirectory(dump_canonical);
  if (!directory_valid) {
    return MakeUnexpected(directory_valid.error());
  }

  // Use weakly_canonical for the target path (may not exist yet)
  std::filesystem::path resolved_canonical = std::filesystem::weakly_canonical(resolved, ec);
  if (ec) {
    return MakeUnexpected(MakeError(ErrorCode::kInvalidArgument, "Invalid filepath: " + ec.message()));
  }

  // Verify resolved path resides strictly within dump directory
  if (resolved_canonical.lexically_relative(dump_canonical) == ".") {
    return MakeUnexpected(
        MakeError(ErrorCode::kInvalidArgument, "Invalid filepath: names the dump directory itself, not a file"));
  }
  if (!IsStrictlyInside(resolved_canonical, dump_canonical)) {
    return MakeUnexpected(MakeError(ErrorCode::kInvalidArgument, "Invalid filepath: path traversal detected"));
  }

  const auto target_parent =
      resolved_canonical.parent_path().empty() ? dump_canonical : resolved_canonical.parent_path();
  auto target_directory_valid = ValidatePrivateDirectory(target_parent);
  if (!target_directory_valid) {
    return MakeUnexpected(target_directory_valid.error());
  }

  return resolved_canonical.string();
}

}  // namespace nvecd::utils
