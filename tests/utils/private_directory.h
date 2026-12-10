/**
 * @file private_directory.h
 * @brief Test directories the server's storage path checks accept under any umask
 *
 * The WAL, snapshot and Unix-socket paths refuse a directory, or an ancestor of
 * one, that a group or other user can write (utils::ValidateSecureDirectoryAncestors).
 * std::filesystem::create_directories applies the process umask, so under a
 * umask of 0002 every directory a test creates is group-writable and refused.
 * Tests create their directories through CreatePrivateDirectories instead.
 */

#pragma once

#include <filesystem>

namespace nvecd::test {

/// Create @p path and each missing ancestor at mode 0700 whatever the umask; true when @p path itself was created.
inline bool CreatePrivateDirectories(const std::filesystem::path& path) {
  namespace fs = std::filesystem;
  fs::path current;
  bool created = false;
  for (const auto& part : path) {
    if (part.empty()) {
      continue;
    }
    current /= part;
    created = fs::create_directory(current);
    if (created) {
      fs::permissions(current, fs::perms::owner_all, fs::perm_options::replace);
    }
  }
  return created;
}

/// Set @p root and every directory under it to 0700 and every file to 0600, for a tree copied from the checkout.
inline void MakeTreePrivate(const std::filesystem::path& root) {
  namespace fs = std::filesystem;
  fs::permissions(root, fs::perms::owner_all, fs::perm_options::replace);
  for (const auto& entry : fs::recursive_directory_iterator(root)) {
    fs::permissions(entry.path(),
                    entry.is_directory() ? fs::perms::owner_all : fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace);
  }
}

}  // namespace nvecd::test
