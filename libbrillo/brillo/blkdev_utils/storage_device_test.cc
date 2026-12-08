// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "brillo/blkdev_utils/storage_device.h"

#include <base/files/file.h>
#include <base/files/scoped_temp_dir.h>
#include <gtest/gtest.h>

namespace brillo {

TEST(StorageDeviceTest, LogicalErasureRejectsInvalidFd) {
  StorageDevice device;
  EXPECT_FALSE(device.ZeroBlockDevice(-1, 0, 4096));
  EXPECT_FALSE(device.DiscardBlockDevice(-1, 0, 4096));
  EXPECT_FALSE(device.SecureDiscardBlockDevice(-1, 0, 4096));
}

TEST(StorageDeviceTest, LogicalErasureOnRegularFileFdReturnsFalse) {
  base::ScopedTempDir temp_dir;
  ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
  base::File file(temp_dir.GetPath().Append("not_a_blkdev"),
                  base::File::FLAG_CREATE | base::File::FLAG_WRITE);
  ASSERT_TRUE(file.IsValid());

  StorageDevice device;
  EXPECT_FALSE(device.ZeroBlockDevice(file.GetPlatformFile(), 0, 4096));
  EXPECT_FALSE(device.DiscardBlockDevice(file.GetPlatformFile(), 0, 4096));
  EXPECT_FALSE(
      device.SecureDiscardBlockDevice(file.GetPlatformFile(), 0, 4096));
}

}  // namespace brillo
