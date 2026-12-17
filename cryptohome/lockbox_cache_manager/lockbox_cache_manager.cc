// Copyright 2023 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cryptohome/lockbox_cache_manager/lockbox_cache_manager.h"

#include <sys/stat.h>

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include <base/files/file.h>
#include <base/files/file_util.h>
#include <base/logging.h>
#include <brillo/file_utils.h>
#include <brillo/files/file_util.h>
#include <libhwsec-foundation/tpm/tpm_version.h>

namespace cryptohome {

namespace {
constexpr size_t kMaxInstallAttributesSize = 1024 * 1024;  // 1 MiB.

MigrationStatus CopyFileAtomic(const base::FilePath& from_path,
                               const base::FilePath& to_path,
                               mode_t mode) {
  // Read the file contents to a string.
  std::string contents;
  if (!base::ReadFileToStringWithMaxSize(from_path, &contents,
                                         kMaxInstallAttributesSize)) {
    LOG(ERROR) << "Failed to read from " << from_path.value();
    return MigrationStatus::kReadFail;
  }
  // Write the contents to the destination path atomically.
  if (!brillo::WriteToFileAtomic(to_path, contents.data(), contents.size(),
                                 mode)) {
    LOG(ERROR) << "Failed to write the contents from " << from_path.value()
               << " to " << to_path.value();
    return MigrationStatus::kCopyFail;
  }
  // Just being extra careful, we sync the destination dir.
  if (!brillo::SyncFileOrDirectory(to_path.DirName(),
                                   /*is_directory=*/true,
                                   /*data_sync*/ false)) {
    LOG(ERROR) << "Failed to sync dir: " << to_path.DirName().value();
    return MigrationStatus::kSyncFail;
  }
  LOG(INFO) << "Install-time attributes content migration successful";
  return MigrationStatus::kSuccess;
}
}  // namespace

LockboxCacheManager::LockboxCacheManager(const base::FilePath& root)
    : metrics_(std::make_unique<Metrics>()),
      platform_(std::make_unique<Platform>()),
      root_(root) {
  install_attrs_old_path_ = root_.Append(filepaths::kLocOldInstallAttrs);
  install_attrs_new_path_ = root_.Append(filepaths::kLocNewInstallAttrs);
  lockbox_cache_path_ = root_.Append(filepaths::kLocLockboxCache);
  lockbox_nvram_file_path_ = root_.Append(filepaths::kLocLockboxNvram);
}

void LockboxCacheManager::InvokeLockboxCacheTool() {
  std::string output;
  std::vector<std::string> argv = {
      "lockbox-cache", "--nvram=" + lockbox_nvram_file_path_.value(),
      "--cache=" + lockbox_cache_path_.value(),
      "--lockbox=" + install_attrs_new_path_.value()};

  if (!platform_->GetAppOutputAndError(std::move(argv), &output)) {
    LOG(WARNING) << output;
  }
}

void LockboxCacheManager::RemoveNvramFile() {
  // DeleteFile() returns true even if the source path is absent, but throws an
  // error that might be confusing. Check with Lstat() first so absent paths
  // stay quiet while pre-existing files and dangling symlinks are unlinked.
  base::stat_wrapper_t st = {};
  if (base::File::Lstat(lockbox_nvram_file_path_, &st) == 0 &&
      !brillo::DeleteFile(lockbox_nvram_file_path_)) {
    LOG(ERROR) << "Failed to remove the nvram file!";
  }
}

bool LockboxCacheManager::Run() {
  // Only needed if tpm version is dynamic. Otherwise, no-op.
  PopulateLockboxNvramFile();

  auto migration_status = MigrateInstallAttributesIfNeeded();
  metrics_->ReportInstallAttributesMigrationStatus(migration_status);

  if (migration_status != MigrationStatus::kNotNeeded &&
      migration_status != MigrationStatus::kSuccess) {
    // Legacy migration is best-effort; do not abort lockbox verification and
    // cache creation on migration failure.
    LOG(ERROR) << "Failed to migrate install-time attributes content!";
  }

  // Pre-work is done. It's time for validation and cache creation.
  if (!CreateLockboxCache()) {
    LOG(WARNING) << "Failed to create lockbox-cache";
    return false;
  }

  // There are no other consumers of the nvram data, so remove it.
  RemoveNvramFile();
  return true;
}

MigrationStatus LockboxCacheManager::MigrateInstallAttributesIfNeeded() {
  base::stat_wrapper_t st = {};
  if (base::File::Lstat(install_attrs_old_path_, &st) != 0) {
    LOG(INFO) << "No legacy install-attributes is found";
    return MigrationStatus::kNotNeeded;
  }
  if (!S_ISREG(st.st_mode)) {
    LOG(WARNING) << "Legacy install-attributes path is not a regular file: "
                 << install_attrs_old_path_.value();
    return MigrationStatus::kNotNeeded;
  }
  LOG(INFO) << "Legacy install-attributes found. Attempting migration...";
  return CopyFileAtomic(install_attrs_old_path_, install_attrs_new_path_, 0644);
}

#if USE_TPM_DYNAMIC

void LockboxCacheManager::PopulateLockboxNvramFile() {
  // Remove any pre-existing nvram file up front so stale or planted files
  // cannot survive early returns or block tpm_manager_client's write under
  // fs.protected_regular.
  RemoveNvramFile();

  // Use tpm_manager to read the NV space.
  // Note: tpm_manager should be available at this stage.

  const char* nvram_index = nullptr;
  bool is_tpm2 = false;
  TPM_SELECT_BEGIN;
  TPM1_SECTION({ nvram_index = "0x20000004"; });
  TPM2_SECTION({
    nvram_index = "0x9da5b0";
    is_tpm2 = true;
  });
  OTHER_TPM_SECTION({
    LOG(ERROR) << "Unsupported TPM platform.";
    nvram_index = "0x9da5b0";
  });
  TPM_SELECT_END;

  std::string index = "--index=" + std::string(nvram_index);
  bool tpm2_space_verified = false;
  if (is_tpm2) {
    std::string info_output;
    if (!platform_->GetAppOutputAndError(
            {"tpm_manager_client", "get_space_info", index}, &info_output)) {
      LOG(WARNING) << "Failed to query lockbox nvram space info: "
                   << info_output;
      return;
    }
    if (info_output.find("NVRAM_RESULT_SUCCESS") != std::string::npos) {
      // Install-attributes lockbox must be created under the owner hierarchy,
      // not the platform hierarchy.
      if (info_output.find("NVRAM_PLATFORM_CREATE") != std::string::npos) {
        LOG(ERROR) << "Lockbox nvram space has NVRAM_PLATFORM_CREATE set; "
                   << "refusing to populate nvram file.";
        return;
      }
      tpm2_space_verified = true;
#if USE_TPM_INSECURE_FALLBACK
    } else if (info_output.find("NVRAM_RESULT_OPERATION_DISABLED") !=
               std::string::npos) {
      // TPM 2.0 is present in sysfs but disallowed by tpm_manager (e.g.
      // non-allowlisted or disabled TPM on Flex). Fall through to read_space
      // so tpm_manager_client writes the 0-byte sentinel expected by
      // CreateLockboxCache().
      LOG(INFO) << "Lockbox nvram operations disabled; falling through to "
                   "read_space: "
                << info_output;
#endif
    } else {
      LOG(INFO) << "Lockbox nvram space info not available: " << info_output;
      return;
    }
  }

  std::string file = "--file=" + lockbox_nvram_file_path_.value();
  std::string output;
  if (!platform_->GetAppOutputAndError(
          {"tpm_manager_client", "read_space", index, file}, &output)) {
    LOG(WARNING) << "Failed to read nvram contents from nvram index: "
                 << output;
    if (tpm2_space_verified) {
      RemoveNvramFile();
    }
    return;
  }

  if (tpm2_space_verified) {
    if (output.find("NVRAM_RESULT_SUCCESS") == std::string::npos) {
      LOG(WARNING) << "Failed to read lockbox nvram space: " << output;
      RemoveNvramFile();
    } else if (base::GetFileSize(lockbox_nvram_file_path_).value_or(0) == 0) {
      LOG(WARNING) << "Lockbox nvram file is missing or empty after "
                      "read_space; removing it.";
      RemoveNvramFile();
    }
  }
}

bool LockboxCacheManager::CreateLockboxCache() {
  if (!base::PathExists(lockbox_nvram_file_path_)) {
    LOG(INFO) << "Missing " << lockbox_nvram_file_path_.value()
              << ", may be intended if "
                 "lockbox nvram contents are empty.";
    return true;
  }
  if (base::GetFileSize(lockbox_nvram_file_path_).value_or(0) > 0) {
    InvokeLockboxCacheTool();
    return true;
  }
  // For TPM-less devices and legacy CR1 devices, pretend like lockbox is
  // supported.
  if (base::PathExists(install_attrs_new_path_)) {
    return base::CopyFile(install_attrs_new_path_, lockbox_cache_path_);
  }
  return true;
}

#else

// no-op
void LockboxCacheManager::PopulateLockboxNvramFile() {}

bool LockboxCacheManager::CreateLockboxCache() {
  if (!base::PathExists(lockbox_nvram_file_path_)) {
    LOG(INFO) << "Missing " << lockbox_nvram_file_path_.value()
              << ", may be intended if "
                 "lockbox nvram contents are empty.";
    return true;
  }
  if (platform_->IsOwnedByRoot(lockbox_nvram_file_path_.value())) {
    InvokeLockboxCacheTool();
    return true;
  }
  LOG(ERROR) << lockbox_nvram_file_path_.value() << " is not owned by root!";
  return false;
}

#endif

}  // namespace cryptohome
