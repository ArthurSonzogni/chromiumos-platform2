// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "vm_tools/concierge/backup_server.h"

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include <cstdint>
#include <string>
#include <vector>

#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/files/scoped_file.h>
#include <base/files/scoped_temp_dir.h>
#include <gtest/gtest.h>

namespace vm_tools::concierge {
namespace {

void PushLe32(std::vector<uint8_t>* out, uint32_t val) {
  out->push_back(static_cast<uint8_t>(val & 0xff));
  out->push_back(static_cast<uint8_t>((val >> 8) & 0xff));
  out->push_back(static_cast<uint8_t>((val >> 16) & 0xff));
  out->push_back(static_cast<uint8_t>((val >> 24) & 0xff));
}

std::vector<uint8_t> MakeSeekableZstdStub(uint32_t compressed_size,
                                          uint32_t decompressed_size,
                                          bool include_metadata_frame) {
  std::vector<uint8_t> out(compressed_size, 0x2a);
  struct Entry {
    uint32_t csize;
    uint32_t dsize;
  };
  std::vector<Entry> entries = {{compressed_size, decompressed_size}};

  if (include_metadata_frame) {
    const std::string meta = "CROSVMEXPMETA";
    PushLe32(&out, 0x184D2A55);
    PushLe32(&out, static_cast<uint32_t>(meta.size()));
    out.insert(out.end(), meta.begin(), meta.end());
    entries.push_back({static_cast<uint32_t>(8 + meta.size()), 0});
  }

  const uint32_t payload_len = static_cast<uint32_t>(entries.size() * 8 + 9);
  PushLe32(&out, 0x184D2A5E);
  PushLe32(&out, payload_len);
  for (const auto& entry : entries) {
    PushLe32(&out, entry.csize);
    PushLe32(&out, entry.dsize);
  }
  PushLe32(&out, static_cast<uint32_t>(entries.size()));
  out.push_back(0x00);
  PushLe32(&out, 0x8F92EAB1);
  return out;
}

base::ScopedFD WriteAndReopenReadOnly(const base::FilePath& path,
                                      const std::vector<uint8_t>& data) {
  EXPECT_TRUE(base::WriteFile(path, data));
  return base::ScopedFD(open(path.value().c_str(), O_RDONLY | O_CLOEXEC));
}

}  // namespace

TEST(BackupServerValidationTest, ValidSeekableZstdWithMetadata) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  base::ScopedFD fd = WriteAndReopenReadOnly(
      dir.GetPath().Append("backup.img.zst"),
      MakeSeekableZstdStub(64, 131072, /*include_metadata_frame=*/true));
  ASSERT_TRUE(fd.is_valid());

  std::string err;
  EXPECT_TRUE(ValidateBackupDiskImageFd(fd.get(), &err)) << err;
}

TEST(BackupServerValidationTest, ValidRawBtrfs) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  std::vector<uint8_t> raw(0x11000, 0);
  memcpy(raw.data() + 0x10040, "_BHRfS_M", 8);
  base::ScopedFD fd =
      WriteAndReopenReadOnly(dir.GetPath().Append("backup.img"), raw);
  ASSERT_TRUE(fd.is_valid());

  std::string err;
  EXPECT_TRUE(ValidateBackupDiskImageFd(fd.get(), &err)) << err;
}

TEST(BackupServerValidationTest, RejectsWritableFdAndDirectoryFd) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath path = dir.GetPath().Append("backup.img.zst");
  ASSERT_TRUE(base::WriteFile(
      path,
      MakeSeekableZstdStub(64, 131072, /*include_metadata_frame=*/false)));

  base::ScopedFD rw_fd(open(path.value().c_str(), O_RDWR | O_CLOEXEC));
  ASSERT_TRUE(rw_fd.is_valid());
  std::string err;
  EXPECT_FALSE(ValidateBackupDiskImageFd(rw_fd.get(), &err));
  EXPECT_NE(err.find("read-only"), std::string::npos);

  base::ScopedFD dir_fd(
      open(dir.GetPath().value().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  ASSERT_TRUE(dir_fd.is_valid());
  err.clear();
  EXPECT_FALSE(ValidateBackupDiskImageFd(dir_fd.get(), &err));
  EXPECT_NE(err.find("regular file"), std::string::npos);
}

TEST(BackupServerValidationTest, RejectsLegacyTiniAndNonSeekableZstd) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());

  // Gzip header (older .tini / .tar.gz container backup).
  std::vector<uint8_t> gzip_data = {0x1F, 0x8B, 0x08, 0x00, 0x00, 0x00,
                                    0x00, 0x00, 0x00, 0x03, 0x00, 0x00,
                                    0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  base::ScopedFD gzip_fd =
      WriteAndReopenReadOnly(dir.GetPath().Append("old.tini"), gzip_data);
  ASSERT_TRUE(gzip_fd.is_valid());
  std::string err;
  EXPECT_FALSE(ValidateBackupDiskImageFd(gzip_fd.get(), &err));
  EXPECT_NE(err.find("legacy container backups"), std::string::npos);

  // Non-seekable standard zstd frame magic.
  std::vector<uint8_t> plain_zstd(64, 0);
  PushLe32(&plain_zstd, 0);
  plain_zstd[0] = 0x28;
  plain_zstd[1] = 0xB5;
  plain_zstd[2] = 0x2F;
  plain_zstd[3] = 0xFD;
  base::ScopedFD zstd_fd =
      WriteAndReopenReadOnly(dir.GetPath().Append("plain.zst"), plain_zstd);
  ASSERT_TRUE(zstd_fd.is_valid());
  err.clear();
  EXPECT_FALSE(ValidateBackupDiskImageFd(zstd_fd.get(), &err));
  EXPECT_NE(err.find("non-seekable zstd"), std::string::npos);
}

TEST(BackupServerValidationTest, RejectsCorruptSeekTable) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());

  std::vector<uint8_t> corrupt =
      MakeSeekableZstdStub(64, 131072, /*include_metadata_frame=*/false);
  // Corrupt the skippable frame magic right before the entries.
  const size_t skippable_magic_off = corrupt.size() - 9 - 8 - 8;
  corrupt[skippable_magic_off] ^= 0xff;
  base::ScopedFD fd =
      WriteAndReopenReadOnly(dir.GetPath().Append("corrupt.zst"), corrupt);
  ASSERT_TRUE(fd.is_valid());

  std::string err;
  EXPECT_FALSE(ValidateBackupDiskImageFd(fd.get(), &err));
  EXPECT_NE(err.find("Corrupted"), std::string::npos);
}

}  // namespace vm_tools::concierge
