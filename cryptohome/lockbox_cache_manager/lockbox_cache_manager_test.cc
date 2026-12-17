// Copyright 2023 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cryptohome/lockbox_cache_manager/lockbox_cache_manager.h"

#include <memory>
#include <string>
#include <vector>

#include <base/files/file.h>
#include <base/files/file_util.h>
#include <base/files/scoped_temp_dir.h>
#include <brillo/files/file_util.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <libhwsec-foundation/tpm/tpm_version.h>

#include "cryptohome/lockbox_cache_manager/mock_platform.h"

using ::testing::_;
using ::testing::Mock;
using ::testing::Return;
using ::testing::StrictMock;

namespace cryptohome {

namespace {
// Helper to create a test file.
bool CreateFile(const base::FilePath& file_path, std::string_view content) {
  if (!base::CreateDirectory(file_path.DirName())) {
    return false;
  }
  return base::WriteFile(file_path, content);
}

#if USE_TPM_DYNAMIC
class ScopedTpmVersionForTesting {
 public:
  explicit ScopedTpmVersionForTesting(hwsec_foundation::tpm::TPMVer ver)
      : prev_(hwsec_foundation::tpm::RuntimeTPMVer()) {
    hwsec_foundation::tpm::RuntimeTPMVer(ver);
  }
  ~ScopedTpmVersionForTesting() { hwsec_foundation::tpm::RuntimeTPMVer(prev_); }

 private:
  hwsec_foundation::tpm::TPMVer prev_;
};
#endif
}  // namespace

class LockboxCacheManagerTest : public ::testing::Test {
 public:
  void SetUp() override {
    ASSERT_TRUE(temp_dir_.CreateUniqueTempDir());
    base_dir_ = temp_dir_.GetPath();
    auto mock_platform = std::make_unique<StrictMock<MockPlatform>>();
    platform_ = mock_platform.get();
    manager_ = std::make_unique<LockboxCacheManager>(base_dir_);
    manager_->SetParamsForTesting(std::move(mock_platform));
    ASSERT_TRUE(
        base::CreateDirectory(manager_->GetLockboxCachePath().DirName()));
  }

 protected:
#if USE_TPM_DYNAMIC
  void ExpectPopulateLockboxNvramFileTpm2Success() {
    EXPECT_CALL(
        *platform_,
        GetAppOutputAndError(
            testing::ElementsAre("tpm_manager_client", "get_space_info", _), _))
        .WillOnce(::testing::DoAll(
            ::testing::SetArgPointee<1>(
                "Message Reply: [tpm_manager.GetSpaceInfoReply] {\n"
                "  result: NVRAM_RESULT_SUCCESS\n"
                "  attributes: {\n"
                "    NVRAM_PERSISTENT_WRITE_LOCK\n"
                "  }\n"
                "}\n"),
            Return(true)));
    EXPECT_CALL(
        *platform_,
        GetAppOutputAndError(
            testing::ElementsAre("tpm_manager_client", "read_space", _, _), _))
        .WillOnce([this](const std::vector<std::string>&, std::string* output) {
          EXPECT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), "nvram"));
          *output =
              "Message Reply: [tpm_manager.ReadSpaceReply] {\n"
              "  result: NVRAM_RESULT_SUCCESS\n"
              "}\n";
          return true;
        });
  }
#endif

  std::unique_ptr<LockboxCacheManager> manager_;
  StrictMock<MockPlatform>* platform_;
  base::FilePath base_dir_;
  base::ScopedTempDir temp_dir_;
};

TEST_F(LockboxCacheManagerTest, MigrationNotNeeded) {
  EXPECT_EQ(MigrationStatus::kNotNeeded,
            manager_->MigrateInstallAttributesIfNeeded());
}

TEST_F(LockboxCacheManagerTest, MigrationSuccess) {
  ASSERT_TRUE(CreateFile(manager_->GetInstallAttrsOldPath(), "foobar"));
  EXPECT_EQ(MigrationStatus::kSuccess,
            manager_->MigrateInstallAttributesIfNeeded());
}

TEST_F(LockboxCacheManagerTest,
       MigrationSuccessInstallAttributesExistInBothLocation) {
  ASSERT_TRUE(CreateFile(manager_->GetInstallAttrsOldPath(), "foobar"));
  ASSERT_TRUE(CreateFile(manager_->GetInstallAttrsNewPath(), "foobar"));
  EXPECT_EQ(MigrationStatus::kSuccess,
            manager_->MigrateInstallAttributesIfNeeded());
}

TEST_F(LockboxCacheManagerTest, MigrationNotNeededForDirectory) {
  ASSERT_TRUE(base::CreateDirectory(manager_->GetInstallAttrsOldPath()));
  EXPECT_EQ(MigrationStatus::kNotNeeded,
            manager_->MigrateInstallAttributesIfNeeded());
  EXPECT_FALSE(base::PathExists(manager_->GetInstallAttrsNewPath()));
}

TEST_F(LockboxCacheManagerTest, MigrationNotNeededForSymlink) {
  base::FilePath target = base_dir_.Append("target_file");
  ASSERT_TRUE(CreateFile(target, "foobar"));
  ASSERT_TRUE(
      base::CreateDirectory(manager_->GetInstallAttrsOldPath().DirName()));
  ASSERT_TRUE(
      base::CreateSymbolicLink(target, manager_->GetInstallAttrsOldPath()));
  EXPECT_EQ(MigrationStatus::kNotNeeded,
            manager_->MigrateInstallAttributesIfNeeded());
  EXPECT_FALSE(base::PathExists(manager_->GetInstallAttrsNewPath()));
}

TEST_F(LockboxCacheManagerTest, MigrationFailsWhenLegacyFileTooLarge) {
  ASSERT_TRUE(CreateFile(manager_->GetInstallAttrsOldPath(),
                         std::string(1024 * 1024 + 1, 'a')));
  EXPECT_EQ(MigrationStatus::kReadFail,
            manager_->MigrateInstallAttributesIfNeeded());
  EXPECT_FALSE(base::PathExists(manager_->GetInstallAttrsNewPath()));
}

TEST_F(LockboxCacheManagerTest, RunSucceedsWithLegacyDirectoryPlanted) {
  ASSERT_TRUE(base::CreateDirectory(manager_->GetInstallAttrsOldPath()));
  ASSERT_TRUE(CreateFile(manager_->GetInstallAttrsNewPath(), "foobar"));

#if USE_TPM_DYNAMIC
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  ExpectPopulateLockboxNvramFileTpm2Success();
#else
  ASSERT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), "nvram"));
  EXPECT_CALL(*platform_,
              IsOwnedByRoot(manager_->GetLockboxNvramFilePath().value()))
      .WillOnce(Return(true));
#endif
  std::vector<std::string> argv = {
      "lockbox-cache", "--nvram=" + manager_->GetLockboxNvramFilePath().value(),
      "--cache=" + manager_->GetLockboxCachePath().value(),
      "--lockbox=" + manager_->GetInstallAttrsNewPath().value()};
  EXPECT_CALL(*platform_, GetAppOutputAndError(argv, _)).WillOnce(Return(true));

  EXPECT_TRUE(manager_->Run());
  EXPECT_FALSE(base::PathExists(manager_->GetLockboxNvramFilePath()));
}

TEST_F(LockboxCacheManagerTest, RunContinuesOnMigrationFailure) {
  // Planting a directory at the destination forces CopyFileAtomic() to fail
  // with EISDIR (kCopyFail). Run() must still execute CreateLockboxCache().
  ASSERT_TRUE(CreateFile(manager_->GetInstallAttrsOldPath(), "foobar"));
  ASSERT_TRUE(base::CreateDirectory(manager_->GetInstallAttrsNewPath()));

#if USE_TPM_DYNAMIC
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  ExpectPopulateLockboxNvramFileTpm2Success();
#else
  ASSERT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), "nvram"));
  EXPECT_CALL(*platform_,
              IsOwnedByRoot(manager_->GetLockboxNvramFilePath().value()))
      .WillOnce(Return(true));
#endif
  std::vector<std::string> argv = {
      "lockbox-cache", "--nvram=" + manager_->GetLockboxNvramFilePath().value(),
      "--cache=" + manager_->GetLockboxCachePath().value(),
      "--lockbox=" + manager_->GetInstallAttrsNewPath().value()};
  EXPECT_CALL(*platform_, GetAppOutputAndError(argv, _)).WillOnce(Return(true));

  EXPECT_TRUE(manager_->Run());
  EXPECT_FALSE(base::PathExists(manager_->GetLockboxNvramFilePath()));
}

#if USE_TPM_DYNAMIC

TEST_F(LockboxCacheManagerTest, LockboxCacheCreationSuccessNoTpm) {
  // Create an empty nvram file
  ASSERT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), ""));
  ASSERT_TRUE(CreateFile(manager_->GetInstallAttrsNewPath(), "foobar"));
  EXPECT_TRUE(manager_->CreateLockboxCache());
}

TEST_F(LockboxCacheManagerTest, LockboxCacheCreationSuccessTpmDynamic) {
  // Create a non-empty nvram file
  ASSERT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), "foobar"));
  ASSERT_TRUE(CreateFile(manager_->GetInstallAttrsNewPath(), "foobar"));

  std::vector<std::string> argv = {
      "lockbox-cache", "--nvram=" + manager_->GetLockboxNvramFilePath().value(),
      "--cache=" + manager_->GetLockboxCachePath().value(),
      "--lockbox=" + manager_->GetInstallAttrsNewPath().value()};
  EXPECT_CALL(*platform_, GetAppOutputAndError(argv, _)).WillOnce(Return(true));

  EXPECT_TRUE(manager_->CreateLockboxCache());

  // First install, no nvram contents
  ASSERT_TRUE(brillo::DeleteFile(manager_->GetLockboxNvramFilePath()));
  EXPECT_TRUE(manager_->CreateLockboxCache());
}

TEST_F(LockboxCacheManagerTest, PopulateLockboxNvramFileTpm2ValidSpace) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  std::vector<std::string> info_argv = {"tpm_manager_client", "get_space_info",
                                        "--index=0x9da5b0"};
  std::vector<std::string> read_argv = {
      "tpm_manager_client", "read_space", "--index=0x9da5b0",
      "--file=" + manager_->GetLockboxNvramFilePath().value()};
  EXPECT_CALL(*platform_, GetAppOutputAndError(info_argv, _))
      .WillOnce(::testing::DoAll(
          ::testing::SetArgPointee<1>(
              "Message Reply: [tpm_manager.GetSpaceInfoReply] {\n"
              "  result: NVRAM_RESULT_SUCCESS\n"
              "  attributes: {\n"
              "    NVRAM_PERSISTENT_WRITE_LOCK\n"
              "  }\n"
              "}\n"),
          Return(true)));
  EXPECT_CALL(*platform_, GetAppOutputAndError(read_argv, _))
      .WillOnce([this](const std::vector<std::string>&, std::string* output) {
        EXPECT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), "nvram"));
        *output =
            "Message Reply: [tpm_manager.ReadSpaceReply] {\n"
            "  result: NVRAM_RESULT_SUCCESS\n"
            "  data: 6E7672616D\n"
            "}\n";
        return true;
      });

  manager_->PopulateLockboxNvramFile();
  EXPECT_TRUE(base::PathExists(manager_->GetLockboxNvramFilePath()));
}

TEST_F(LockboxCacheManagerTest, PopulateLockboxNvramFileTpm2OperationDisabled) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  std::vector<std::string> info_argv = {"tpm_manager_client", "get_space_info",
                                        "--index=0x9da5b0"};
  EXPECT_CALL(*platform_, GetAppOutputAndError(info_argv, _))
      .WillOnce(::testing::DoAll(
          ::testing::SetArgPointee<1>(
              "Message Reply: [tpm_manager.GetSpaceInfoReply] {\n"
              "  result: NVRAM_RESULT_OPERATION_DISABLED\n"
              "  attributes: {}\n"
              "}\n"),
          Return(true)));
#if USE_TPM_INSECURE_FALLBACK
  std::vector<std::string> read_argv = {
      "tpm_manager_client", "read_space", "--index=0x9da5b0",
      "--file=" + manager_->GetLockboxNvramFilePath().value()};
  EXPECT_CALL(*platform_, GetAppOutputAndError(read_argv, _))
      .WillOnce([this](const std::vector<std::string>&, std::string* output) {
        EXPECT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), ""));
        *output =
            "Message Reply: [tpm_manager.ReadSpaceReply] {\n"
            "  result: NVRAM_RESULT_OPERATION_DISABLED\n"
            "}\n";
        return true;
      });

  manager_->PopulateLockboxNvramFile();
  EXPECT_TRUE(base::PathExists(manager_->GetLockboxNvramFilePath()));
  EXPECT_EQ(base::GetFileSize(manager_->GetLockboxNvramFilePath()).value_or(-1),
            0);
#else
  manager_->PopulateLockboxNvramFile();
  EXPECT_FALSE(base::PathExists(manager_->GetLockboxNvramFilePath()));
#endif
}

TEST_F(LockboxCacheManagerTest,
       PopulateLockboxNvramFileTpm2DeletesFileOnReadSpaceError) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  std::vector<std::string> info_argv = {"tpm_manager_client", "get_space_info",
                                        "--index=0x9da5b0"};
  std::vector<std::string> read_argv = {
      "tpm_manager_client", "read_space", "--index=0x9da5b0",
      "--file=" + manager_->GetLockboxNvramFilePath().value()};
  EXPECT_CALL(*platform_, GetAppOutputAndError(info_argv, _))
      .WillOnce(::testing::DoAll(
          ::testing::SetArgPointee<1>(
              "Message Reply: [tpm_manager.GetSpaceInfoReply] {\n"
              "  result: NVRAM_RESULT_SUCCESS\n"
              "  attributes: {\n"
              "    NVRAM_PERSISTENT_WRITE_LOCK\n"
              "  }\n"
              "}\n"),
          Return(true)));
  EXPECT_CALL(*platform_, GetAppOutputAndError(read_argv, _))
      .WillOnce([this](const std::vector<std::string>&, std::string* output) {
        EXPECT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), ""));
        *output =
            "Message Reply: [tpm_manager.ReadSpaceReply] {\n"
            "  result: NVRAM_RESULT_DEVICE_ERROR\n"
            "}\n";
        return true;
      });

  manager_->PopulateLockboxNvramFile();
  EXPECT_FALSE(base::PathExists(manager_->GetLockboxNvramFilePath()));
}

TEST_F(LockboxCacheManagerTest,
       PopulateLockboxNvramFileTpm2DeletesFileOnReadSpaceCommandFailure) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  std::vector<std::string> info_argv = {"tpm_manager_client", "get_space_info",
                                        "--index=0x9da5b0"};
  std::vector<std::string> read_argv = {
      "tpm_manager_client", "read_space", "--index=0x9da5b0",
      "--file=" + manager_->GetLockboxNvramFilePath().value()};
  EXPECT_CALL(*platform_, GetAppOutputAndError(info_argv, _))
      .WillOnce(::testing::DoAll(
          ::testing::SetArgPointee<1>(
              "Message Reply: [tpm_manager.GetSpaceInfoReply] {\n"
              "  result: NVRAM_RESULT_SUCCESS\n"
              "  attributes: {\n"
              "    NVRAM_PERSISTENT_WRITE_LOCK\n"
              "  }\n"
              "}\n"),
          Return(true)));
  EXPECT_CALL(*platform_, GetAppOutputAndError(read_argv, _))
      .WillOnce([this](const std::vector<std::string>&, std::string*) {
        EXPECT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), ""));
        return false;
      });

  manager_->PopulateLockboxNvramFile();
  EXPECT_FALSE(base::PathExists(manager_->GetLockboxNvramFilePath()));
}

TEST_F(LockboxCacheManagerTest,
       PopulateLockboxNvramFileTpm2RejectsPlatformCreate) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  std::vector<std::string> info_argv = {"tpm_manager_client", "get_space_info",
                                        "--index=0x9da5b0"};
  EXPECT_CALL(*platform_, GetAppOutputAndError(info_argv, _))
      .WillOnce(::testing::DoAll(
          ::testing::SetArgPointee<1>(
              "Message Reply: [tpm_manager.GetSpaceInfoReply] {\n"
              "  result: NVRAM_RESULT_SUCCESS\n"
              "  attributes: {\n"
              "    NVRAM_PERSISTENT_WRITE_LOCK,\n"
              "    NVRAM_PLATFORM_CREATE\n"
              "  }\n"
              "}\n"),
          Return(true)));

  manager_->PopulateLockboxNvramFile();
  EXPECT_FALSE(base::PathExists(manager_->GetLockboxNvramFilePath()));
}

TEST_F(LockboxCacheManagerTest,
       PopulateLockboxNvramFileTpm2RejectsGetSpaceInfoError) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  std::vector<std::string> info_argv = {"tpm_manager_client", "get_space_info",
                                        "--index=0x9da5b0"};
  EXPECT_CALL(*platform_, GetAppOutputAndError(info_argv, _))
      .WillOnce(::testing::DoAll(
          ::testing::SetArgPointee<1>(
              "Message Reply: [tpm_manager.GetSpaceInfoReply] {\n"
              "  result: NVRAM_RESULT_SPACE_DOES_NOT_EXIST\n"
              "  attributes: {}\n"
              "}\n"),
          Return(true)));

  manager_->PopulateLockboxNvramFile();
  EXPECT_FALSE(base::PathExists(manager_->GetLockboxNvramFilePath()));
}

TEST_F(LockboxCacheManagerTest,
       PopulateLockboxNvramFileTpm2RejectsCommandFailure) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  std::vector<std::string> info_argv = {"tpm_manager_client", "get_space_info",
                                        "--index=0x9da5b0"};
  EXPECT_CALL(*platform_, GetAppOutputAndError(info_argv, _))
      .WillOnce(Return(false));

  manager_->PopulateLockboxNvramFile();
  EXPECT_FALSE(base::PathExists(manager_->GetLockboxNvramFilePath()));
}

TEST_F(LockboxCacheManagerTest, PopulateLockboxNvramFileTpm1SkipsSpaceInfo) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM1);
  std::vector<std::string> read_argv = {
      "tpm_manager_client", "read_space", "--index=0x20000004",
      "--file=" + manager_->GetLockboxNvramFilePath().value()};
  EXPECT_CALL(*platform_, GetAppOutputAndError(read_argv, _))
      .WillOnce(Return(true));

  manager_->PopulateLockboxNvramFile();
}

TEST_F(LockboxCacheManagerTest, PopulateLockboxNvramFileNoTpmSkipsSpaceInfo) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kNoTPM);
  std::vector<std::string> read_argv = {
      "tpm_manager_client", "read_space", "--index=0x9da5b0",
      "--file=" + manager_->GetLockboxNvramFilePath().value()};
  EXPECT_CALL(*platform_, GetAppOutputAndError(read_argv, _))
      .WillOnce(Return(true));

  manager_->PopulateLockboxNvramFile();
}

TEST_F(LockboxCacheManagerTest,
       PopulateLockboxNvramFileTpm2DeletesEmptyFileOnReadSpaceSuccess) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  std::vector<std::string> info_argv = {"tpm_manager_client", "get_space_info",
                                        "--index=0x9da5b0"};
  std::vector<std::string> read_argv = {
      "tpm_manager_client", "read_space", "--index=0x9da5b0",
      "--file=" + manager_->GetLockboxNvramFilePath().value()};
  EXPECT_CALL(*platform_, GetAppOutputAndError(info_argv, _))
      .WillOnce(::testing::DoAll(
          ::testing::SetArgPointee<1>(
              "Message Reply: [tpm_manager.GetSpaceInfoReply] {\n"
              "  result: NVRAM_RESULT_SUCCESS\n"
              "  attributes: {\n"
              "    NVRAM_PERSISTENT_WRITE_LOCK\n"
              "  }\n"
              "}\n"),
          Return(true)));
  EXPECT_CALL(*platform_, GetAppOutputAndError(read_argv, _))
      .WillOnce([this](const std::vector<std::string>&, std::string* output) {
        EXPECT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), ""));
        *output =
            "Message Reply: [tpm_manager.ReadSpaceReply] {\n"
            "  result: NVRAM_RESULT_SUCCESS\n"
            "}\n";
        return true;
      });

  manager_->PopulateLockboxNvramFile();
  EXPECT_FALSE(base::PathExists(manager_->GetLockboxNvramFilePath()));
}

TEST_F(LockboxCacheManagerTest,
       PopulateLockboxNvramFileTpm2RemovesPreexistingFileOnPlatformCreate) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  ASSERT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), ""));
  std::vector<std::string> info_argv = {"tpm_manager_client", "get_space_info",
                                        "--index=0x9da5b0"};
  EXPECT_CALL(*platform_, GetAppOutputAndError(info_argv, _))
      .WillOnce(::testing::DoAll(
          ::testing::SetArgPointee<1>(
              "Message Reply: [tpm_manager.GetSpaceInfoReply] {\n"
              "  result: NVRAM_RESULT_SUCCESS\n"
              "  attributes: {\n"
              "    NVRAM_PERSISTENT_WRITE_LOCK,\n"
              "    NVRAM_PLATFORM_CREATE\n"
              "  }\n"
              "}\n"),
          Return(true)));

  manager_->PopulateLockboxNvramFile();
  EXPECT_FALSE(base::PathExists(manager_->GetLockboxNvramFilePath()));
}

TEST_F(LockboxCacheManagerTest,
       PopulateLockboxNvramFileTpm2RemovesPreexistingFileOnGetSpaceInfoError) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  ASSERT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), ""));
  std::vector<std::string> info_argv = {"tpm_manager_client", "get_space_info",
                                        "--index=0x9da5b0"};
  EXPECT_CALL(*platform_, GetAppOutputAndError(info_argv, _))
      .WillOnce(::testing::DoAll(
          ::testing::SetArgPointee<1>(
              "Message Reply: [tpm_manager.GetSpaceInfoReply] {\n"
              "  result: NVRAM_RESULT_SPACE_DOES_NOT_EXIST\n"
              "  attributes: {}\n"
              "}\n"),
          Return(true)));

  manager_->PopulateLockboxNvramFile();
  EXPECT_FALSE(base::PathExists(manager_->GetLockboxNvramFilePath()));
}

TEST_F(LockboxCacheManagerTest,
       PopulateLockboxNvramFileTpm2RemovesPreexistingDanglingSymlink) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  ASSERT_TRUE(
      base::CreateDirectory(manager_->GetLockboxNvramFilePath().DirName()));
  ASSERT_TRUE(base::CreateSymbolicLink(base_dir_.Append("nonexistent_target"),
                                       manager_->GetLockboxNvramFilePath()));
  std::vector<std::string> info_argv = {"tpm_manager_client", "get_space_info",
                                        "--index=0x9da5b0"};
  EXPECT_CALL(*platform_, GetAppOutputAndError(info_argv, _))
      .WillOnce(Return(false));

  manager_->PopulateLockboxNvramFile();
  base::stat_wrapper_t st = {};
  EXPECT_NE(base::File::Lstat(manager_->GetLockboxNvramFilePath(), &st), 0);
}

TEST_F(LockboxCacheManagerTest,
       PopulateLockboxNvramFileRemovesPreexistingFileBeforeReadSpace) {
  ScopedTpmVersionForTesting scoped_tpm(hwsec_foundation::tpm::TPMVer::kTPM2);
  ASSERT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), "stale"));
  std::vector<std::string> info_argv = {"tpm_manager_client", "get_space_info",
                                        "--index=0x9da5b0"};
  std::vector<std::string> read_argv = {
      "tpm_manager_client", "read_space", "--index=0x9da5b0",
      "--file=" + manager_->GetLockboxNvramFilePath().value()};
  EXPECT_CALL(*platform_, GetAppOutputAndError(info_argv, _))
      .WillOnce(::testing::DoAll(
          ::testing::SetArgPointee<1>(
              "Message Reply: [tpm_manager.GetSpaceInfoReply] {\n"
              "  result: NVRAM_RESULT_SUCCESS\n"
              "  attributes: {\n"
              "    NVRAM_PERSISTENT_WRITE_LOCK\n"
              "  }\n"
              "}\n"),
          Return(true)));
  EXPECT_CALL(*platform_, GetAppOutputAndError(read_argv, _))
      .WillOnce([this](const std::vector<std::string>&, std::string* output) {
        EXPECT_FALSE(base::PathExists(manager_->GetLockboxNvramFilePath()));
        EXPECT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), "nvram"));
        *output =
            "Message Reply: [tpm_manager.ReadSpaceReply] {\n"
            "  result: NVRAM_RESULT_SUCCESS\n"
            "  data: 6E7672616D\n"
            "}\n";
        return true;
      });

  manager_->PopulateLockboxNvramFile();
  EXPECT_TRUE(base::PathExists(manager_->GetLockboxNvramFilePath()));
}

#else

TEST_F(LockboxCacheManagerTest, LockboxCacheCreationSuccessNormalDevice) {
  // Create a non-empty nvram file
  ASSERT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), "foobar"));
  EXPECT_CALL(*platform_,
              IsOwnedByRoot(manager_->GetLockboxNvramFilePath().value()))
      .WillOnce(Return(true));
  std::vector<std::string> argv = {
      "lockbox-cache", "--nvram=" + manager_->GetLockboxNvramFilePath().value(),
      "--cache=" + manager_->GetLockboxCachePath().value(),
      "--lockbox=" + manager_->GetInstallAttrsNewPath().value()};
  EXPECT_CALL(*platform_, GetAppOutputAndError(argv, _)).WillOnce(Return(true));

  EXPECT_TRUE(manager_->CreateLockboxCache());

  // First install, no nvram contents
  ASSERT_TRUE(brillo::DeleteFile(manager_->GetLockboxNvramFilePath()));
  EXPECT_TRUE(manager_->CreateLockboxCache());
}

TEST_F(LockboxCacheManagerTest, LockboxCacheCreationFailureNormalDevice) {
  // Create a non-empty nvram file
  ASSERT_TRUE(CreateFile(manager_->GetLockboxNvramFilePath(), "foobar"));
  EXPECT_CALL(*platform_,
              IsOwnedByRoot(manager_->GetLockboxNvramFilePath().value()))
      .WillOnce(Return(false));
  EXPECT_FALSE(manager_->CreateLockboxCache());
}

#endif

}  // namespace cryptohome
