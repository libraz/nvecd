/**
 * @file path_utils_test.cpp
 * @brief Unit tests for ValidateDumpPath
 */

#include "utils/path_utils.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "private_directory.h"

using namespace nvecd::utils;

class PathUtilsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Give every case its own directory. Cases run as separate processes under
    // a parallel test run, so a shared fixed path lets one case's TearDown()
    // delete the directory another case is still working in.
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    test_dir_ =
        std::filesystem::temp_directory_path() / ("nvecd_path_test_" + std::to_string(::getpid()) + "_" + info->name());
    // A previous run killed mid-test can leave the directory behind with the
    // relaxed permissions one of the cases sets; start from a known state.
    std::filesystem::remove_all(test_dir_);
    nvecd::test::CreatePrivateDirectories(test_dir_);
  }

  void TearDown() override { std::filesystem::remove_all(test_dir_); }

  std::filesystem::path test_dir_;
};

TEST_F(PathUtilsTest, ValidRelativePath) {
  auto result = ValidateDumpPath("snapshot.dmp", test_dir_.string());
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->find("snapshot.dmp") != std::string::npos);
}

TEST_F(PathUtilsTest, PathTraversalRejected) {
  auto result = ValidateDumpPath("../etc/passwd", test_dir_.string());
  EXPECT_FALSE(result.has_value());
}

TEST_F(PathUtilsTest, AbsolutePathWithinDumpDir) {
  // Absolute path that is inside the dump dir should succeed
  std::string abs_path = (test_dir_ / "valid.dmp").string();
  auto result = ValidateDumpPath(abs_path, test_dir_.string());
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->find("valid.dmp") != std::string::npos);
}

TEST_F(PathUtilsTest, AbsolutePathOutsideDumpDir) {
  auto result = ValidateDumpPath("/tmp/outside.dmp", test_dir_.string());
  EXPECT_FALSE(result.has_value());
}

TEST_F(PathUtilsTest, NonExistentDumpDir) {
  auto result = ValidateDumpPath("file.dmp", "/nonexistent/dir");
  EXPECT_FALSE(result.has_value());
}

TEST_F(PathUtilsTest, EmptyFilepathRejected) {
  // An empty filepath names no file, so it is refused before any path is built
  // from it.
  auto result = ValidateDumpPath("", test_dir_.string());
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kInvalidArgument);
  EXPECT_NE(result.error().message().find("must not be empty"), std::string::npos) << result.error().message();
}

TEST_F(PathUtilsTest, EmptyFilepathRejectedFromWorkingDirectoryInsideDumpDir) {
  // The refusal must follow from the input, not from where the process runs.
  // An empty path is never joined to dump_dir, and canonicalizing it yields the
  // working directory, so a containment-only check would accept an empty path
  // from a service started in its own data directory -- an ordinary way to run
  // a daemon -- and hand back the dump directory itself as a writable target.
  const auto previous_directory = std::filesystem::current_path();
  ASSERT_EQ(::chdir(test_dir_.c_str()), 0);
  auto result = ValidateDumpPath("", test_dir_.string());
  ASSERT_EQ(::chdir(previous_directory.c_str()), 0);

  ASSERT_FALSE(result.has_value()) << "empty filepath accepted, resolving to " << result.value();
  EXPECT_EQ(result.error().code(), ErrorCode::kInvalidArgument);
  EXPECT_NE(result.error().message().find("must not be empty"), std::string::npos) << result.error().message();
}

TEST_F(PathUtilsTest, NestedRelativePath) {
  // Create a subdirectory so weakly_canonical can resolve through it
  nvecd::test::CreatePrivateDirectories(test_dir_ / "subdir");
  auto result = ValidateDumpPath("subdir/file.dmp", test_dir_.string());
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->find("subdir") != std::string::npos);
  EXPECT_TRUE(result->find("file.dmp") != std::string::npos);
}

TEST_F(PathUtilsTest, DoubleDotsInsideAFilenameAreAccepted) {
  // Only a ".." component is traversal; two dots inside a name are not.
  for (const char* name : {"nightly..v2.dmp", "..leading.dmp"}) {
    auto result = ValidateDumpPath(name, test_dir_.string(), DumpPathUse::kRecoveryBase);
    ASSERT_TRUE(result.has_value()) << name << ": " << result.error().message();
    EXPECT_EQ(std::filesystem::path(*result).filename().string(), std::string(name));
  }
}

TEST_F(PathUtilsTest, DotDotComponentRejectedEvenWhenItStaysInside) {
  nvecd::test::CreatePrivateDirectories(test_dir_ / "subdir");
  auto result = ValidateDumpPath("subdir/../inside.dmp", test_dir_.string());
  ASSERT_FALSE(result.has_value());
  EXPECT_NE(result.error().message().find("path traversal"), std::string::npos) << result.error().message();
}

TEST_F(PathUtilsTest, PathNamingTheDumpDirectoryItselfRejected) {
  for (const std::string& path : {std::string("."), std::string("./"), test_dir_.string()}) {
    auto result = ValidateDumpPath(path, test_dir_.string());
    ASSERT_FALSE(result.has_value()) << path << " resolved to " << result.value();
    EXPECT_EQ(result.error().code(), ErrorCode::kInvalidArgument) << path;
    EXPECT_NE(result.error().message().find("dump directory itself"), std::string::npos)
        << path << ": " << result.error().message();
  }
}

TEST_F(PathUtilsTest, SymlinkEscapingTheDumpDirectoryRejected) {
  const auto outside = test_dir_.parent_path() / ("nvecd_path_outside_" + std::to_string(::getpid()));
  nvecd::test::CreatePrivateDirectories(outside);
  std::error_code error;
  std::filesystem::create_directory_symlink(outside, test_dir_ / "escape", error);
  ASSERT_FALSE(error) << error.message();

  auto result = ValidateDumpPath("escape/snapshot.dmp", test_dir_.string());
  std::filesystem::remove_all(outside, error);
  ASSERT_FALSE(result.has_value()) << "escaping symlink resolved to " << result.value();
  EXPECT_NE(result.error().message().find("path traversal"), std::string::npos) << result.error().message();
}

TEST_F(PathUtilsTest, TimestampedDumpSaveFallbackNameIsAValidRecoveryBase) {
  auto result = ValidateDumpPath("snapshot_20261021_120000.dmp", test_dir_.string(), DumpPathUse::kRecoveryBase);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(std::filesystem::path(*result).parent_path(), std::filesystem::canonical(test_dir_));
}

TEST_F(PathUtilsTest, GroupWritableDumpDirectoryRejected) {
  ASSERT_EQ(::chmod(test_dir_.c_str(), 0770), 0);
  auto result = ValidateDumpPath("snapshot.dmp", test_dir_.string());
  EXPECT_FALSE(result.has_value());
}

TEST_F(PathUtilsTest, GroupWritableNestedDirectoryRejected) {
  const auto nested = test_dir_ / "nested";
  ASSERT_TRUE(nvecd::test::CreatePrivateDirectories(nested));
  ASSERT_EQ(::chmod(nested.c_str(), 0770), 0);

  auto result = ValidateDumpPath("nested/snapshot.dmp", test_dir_.string());
  EXPECT_FALSE(result.has_value());
}

TEST_F(PathUtilsTest, ResolvesStoragePathThroughPrivateSymlink) {
  const auto symlink_path = test_dir_.parent_path() / ("nvecd_path_link_" + std::to_string(::getpid()));
  std::error_code error;
  std::filesystem::create_directory_symlink(test_dir_, symlink_path, error);
  ASSERT_FALSE(error) << error.message();

  auto result = ResolvePrivateStoragePath(symlink_path / "snapshot.dmp");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->parent_path(), std::filesystem::canonical(test_dir_));

  std::filesystem::remove(symlink_path, error);
}

TEST_F(PathUtilsTest, DirectoryDescriptorPreventsAncestorRenameRedirection) {
  const auto original = test_dir_ / "private";
  const auto moved = test_dir_ / "private-moved";
  ASSERT_TRUE(nvecd::test::CreatePrivateDirectories(original));
  ASSERT_EQ(::chmod(original.c_str(), 0700), 0);

  auto target_result = PrivateStorageTarget::Open(original / "snapshot.dmp");
  ASSERT_TRUE(target_result.has_value()) << target_result.error().message();
  auto target = std::move(target_result.value());

  std::filesystem::rename(original, moved);
  ASSERT_TRUE(nvecd::test::CreatePrivateDirectories(original));
  ASSERT_EQ(::chmod(original.c_str(), 0700), 0);

  auto temporary_result = target.CreateTemporaryFile();
  ASSERT_TRUE(temporary_result.has_value()) << temporary_result.error().message();
  auto temporary = std::move(temporary_result.value());
  constexpr char contents[] = "trusted";
  ASSERT_EQ(::write(temporary.Get(), contents, sizeof(contents) - 1), static_cast<ssize_t>(sizeof(contents) - 1));
  ASSERT_TRUE(target.Publish(temporary).has_value());

  EXPECT_TRUE(std::filesystem::exists(moved / "snapshot.dmp"));
  EXPECT_FALSE(std::filesystem::exists(original / "snapshot.dmp"));
}

namespace {

mode_t ModeOf(const std::filesystem::path& path) {
  struct stat info {};
  EXPECT_EQ(::stat(path.c_str(), &info), 0) << path;
  return info.st_mode & 07777;
}

}  // namespace

TEST_F(PathUtilsTest, EnsurePrivateDirectoryCreatesParentsPrivate) {
  const auto leaf = test_dir_ / "a" / "b" / "c";
  auto result = EnsurePrivateDirectory("snapshot.dir", leaf);
  ASSERT_TRUE(result.has_value()) << result.error().message();

  for (const auto& level : {test_dir_ / "a", test_dir_ / "a" / "b", leaf}) {
    EXPECT_TRUE(std::filesystem::is_directory(level)) << level;
    EXPECT_EQ(ModeOf(level), 0700U) << level;
  }
  // The writability probe leaves nothing behind.
  EXPECT_TRUE(std::filesystem::is_empty(leaf));
}

TEST_F(PathUtilsTest, EnsurePrivateDirectoryLeavesExistingModesAlone) {
  const auto existing = test_dir_ / "shared";
  ASSERT_TRUE(nvecd::test::CreatePrivateDirectories(existing));
  ASSERT_EQ(::chmod(existing.c_str(), 0755), 0);

  auto result = EnsurePrivateDirectory("wal.dir", existing / "inner");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(ModeOf(existing), 0755U);
  EXPECT_EQ(ModeOf(existing / "inner"), 0700U);

  // An existing leaf is accepted unchanged, and so is a second call.
  ASSERT_EQ(::chmod((existing / "inner").c_str(), 0750), 0);
  ASSERT_TRUE(EnsurePrivateDirectory("wal.dir", existing / "inner").has_value());
  EXPECT_EQ(ModeOf(existing / "inner"), 0750U);
}

TEST_F(PathUtilsTest, EnsurePrivateDirectoryReportsKeyPathAndReason) {
  const auto blocker = test_dir_ / "file";
  std::ofstream(blocker) << "x";

  for (const auto& target : {blocker, blocker / "below"}) {
    auto result = EnsurePrivateDirectory("snapshot.dir", target);
    ASSERT_FALSE(result.has_value()) << target;
    EXPECT_EQ(result.error().code(), ErrorCode::kStorageWriteError);
    EXPECT_EQ(result.error().message(), "snapshot.dir " + target.string() + ": " + std::strerror(ENOTDIR));
  }
  EXPECT_EQ(EnsurePrivateDirectory("wal.dir", blocker).error().message(),
            "wal.dir " + blocker.string() + ": Not a directory");
}

TEST_F(PathUtilsTest, EnsurePrivateDirectoryReportsUnwritableDirectory) {
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root bypasses directory permissions";
  }
  const auto locked = test_dir_ / "locked";
  ASSERT_TRUE(nvecd::test::CreatePrivateDirectories(locked));
  ASSERT_EQ(::chmod(locked.c_str(), 0500), 0);

  // Existing but read-only: the probe file fails.
  auto probe = EnsurePrivateDirectory("snapshot.dir", locked);
  // A missing child cannot be created under it.
  auto create = EnsurePrivateDirectory("snapshot.dir", locked / "child");
  ASSERT_EQ(::chmod(locked.c_str(), 0700), 0);

  ASSERT_FALSE(probe.has_value());
  EXPECT_EQ(probe.error().code(), ErrorCode::kStorageWriteError);
  EXPECT_EQ(probe.error().message(), "snapshot.dir " + locked.string() + ": " + std::strerror(EACCES));
  ASSERT_FALSE(create.has_value());
  EXPECT_EQ(create.error().code(), ErrorCode::kStorageWriteError);
  EXPECT_EQ(create.error().message(), "snapshot.dir " + (locked / "child").string() + ": " + std::strerror(EACCES));
  EXPECT_FALSE(std::filesystem::exists(locked / "child"));
}

TEST(PathTokenRulesTest, IsSingleTokenRejectsWhitespaceControlAndDelete) {
  EXPECT_TRUE(IsSingleToken("nightly..v2.dmp"));
  EXPECT_TRUE(IsSingleToken("caf\xC3\xA9.dmp"));
  for (const char* value : {"a b", "a\tb", "a\r\nb", "a\x01", "a\x7F"}) {
    EXPECT_FALSE(IsSingleToken(value)) << value;
  }
  EXPECT_FALSE(IsSingleToken(std::string("a\0b", 3)));
}

TEST(PathTokenRulesTest, HasParentComponentMatchesOnlyAWholeComponent) {
  EXPECT_TRUE(HasParentComponent(".."));
  EXPECT_TRUE(HasParentComponent("../x"));
  EXPECT_TRUE(HasParentComponent("a/../b"));
  EXPECT_FALSE(HasParentComponent("nightly..v2.dmp"));
  EXPECT_FALSE(HasParentComponent("..hidden/x"));
  EXPECT_FALSE(HasParentComponent("./x"));
}

TEST(PathTokenRulesTest, IsStrictlyInsideExcludesTheRootAndEscapes) {
  const std::filesystem::path root = "/data/dumps";
  EXPECT_TRUE(IsStrictlyInside("/data/dumps/a.dmp", root));
  EXPECT_TRUE(IsStrictlyInside("/data/dumps/sub/a.dmp", root));
  EXPECT_FALSE(IsStrictlyInside("/data/dumps", root));
  EXPECT_FALSE(IsStrictlyInside("/data/dumps/", root));
  EXPECT_FALSE(IsStrictlyInside("/data/other/a.dmp", root));
  EXPECT_FALSE(IsStrictlyInside("/data", root));
}
