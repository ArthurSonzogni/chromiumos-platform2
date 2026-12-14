// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "imageloader/mount_util.h"

#include <sys/mount.h>

#include <base/files/file_path.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <libstorage/platform/mock_platform.h>

using ::testing::_;
using ::testing::Return;

namespace imageloader {
namespace {

constexpr uint32_t kExpectedMountFlags = MS_NODEV | MS_NOSUID | MS_NOEXEC;

// Verify InitMountBase creates the directory, mounts a tmpfs with mode=0755,
// and marks the mount point shared (stripping trailing slashes).
TEST(MountUtilTest, InitMountBaseCreatesAndMountsSharedTmpfs) {
  libstorage::MockPlatform platform;
  const base::FilePath mount_base("/run/imageloader");

  EXPECT_CALL(platform, Mount(base::FilePath("imageloader"), mount_base,
                              "tmpfs", kExpectedMountFlags, "mode=0755"))
      .WillOnce(Return(true));
  EXPECT_CALL(platform, Mount(base::FilePath(), mount_base, "", MS_SHARED, ""))
      .WillOnce(Return(true));

  EXPECT_TRUE(InitMountBase(&platform, base::FilePath("/run/imageloader/")));
  EXPECT_TRUE(platform.DirectoryExists(mount_base));
}

// Verify InitMountBase is a no-op if the mount directory already exists.
TEST(MountUtilTest, InitMountBaseAlreadyExists) {
  libstorage::MockPlatform platform;
  const base::FilePath mount_base("/run/imageloader");
  ASSERT_TRUE(platform.CreateDirectory(mount_base));
  EXPECT_CALL(platform, Mount(_, _, _, _, _)).Times(0);

  EXPECT_TRUE(InitMountBase(&platform, mount_base));
  EXPECT_TRUE(platform.DirectoryExists(mount_base));
}

// Verify InitMountBase deletes the directory if mounting tmpfs fails so a
// later caller can retry initialization.
TEST(MountUtilTest, InitMountBaseTmpfsFailureDeletesDir) {
  libstorage::MockPlatform platform;
  const base::FilePath mount_base("/run/imageloader");

  EXPECT_CALL(platform, Mount(base::FilePath("imageloader"), mount_base,
                              "tmpfs", kExpectedMountFlags, "mode=0755"))
      .WillOnce(Return(false));

  EXPECT_FALSE(InitMountBase(&platform, mount_base));
  EXPECT_FALSE(platform.DirectoryExists(mount_base));
}

// Verify InitMountBase unmounts and deletes the directory if marking the mount
// MS_SHARED fails so a later caller can retry both mounts.
TEST(MountUtilTest, InitMountBaseSharedFailureUnmountsAndDeletes) {
  libstorage::MockPlatform platform;
  const base::FilePath mount_base("/run/imageloader");

  EXPECT_CALL(platform, Mount(base::FilePath("imageloader"), mount_base,
                              "tmpfs", kExpectedMountFlags, "mode=0755"))
      .WillOnce(Return(true));
  EXPECT_CALL(platform, Mount(base::FilePath(), mount_base, "", MS_SHARED, ""))
      .WillOnce(Return(false));
  EXPECT_CALL(platform, Unmount(mount_base, false, nullptr))
      .WillOnce(Return(true));

  EXPECT_FALSE(InitMountBase(&platform, mount_base));
  EXPECT_FALSE(platform.DirectoryExists(mount_base));
}

// Verify InitMountBaseUnderRoot joins kImageloaderMountBase under a custom
// root path.
TEST(MountUtilTest, InitMountBaseUnderRoot) {
  libstorage::MockPlatform platform;
  const base::FilePath root("/fake_root");
  const base::FilePath expected_dir("/fake_root/run/imageloader");

  EXPECT_CALL(platform, Mount(base::FilePath("imageloader"), expected_dir,
                              "tmpfs", kExpectedMountFlags, "mode=0755"))
      .WillOnce(Return(true));
  EXPECT_CALL(platform,
              Mount(base::FilePath(), expected_dir, "", MS_SHARED, ""))
      .WillOnce(Return(true));

  EXPECT_TRUE(InitMountBaseUnderRoot(&platform, root));
  EXPECT_TRUE(platform.DirectoryExists(expected_dir));
}

}  // namespace
}  // namespace imageloader
