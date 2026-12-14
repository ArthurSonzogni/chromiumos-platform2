// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "imageloader/mount_util.h"

#include <sys/mount.h>

#include <cstdint>
#include <string_view>

#include <base/files/file_path.h>
#include <base/logging.h>
#include <chromeos/constants/imageloader.h>
#include <libstorage/platform/platform.h>

namespace imageloader {

namespace {

constexpr char kMountSource[] = "imageloader";
constexpr char kMountType[] = "tmpfs";
constexpr uint32_t kMountFlags = MS_NODEV | MS_NOSUID | MS_NOEXEC;
constexpr char kMountOptions[] = "mode=0755";

}  // namespace

bool InitMountBase(libstorage::Platform* platform,
                   const base::FilePath& mount_base) {
  const base::FilePath dir = mount_base.StripTrailingSeparators();
  if (platform->DirectoryExists(dir)) {
    return true;
  }
  if (!platform->CreateDirectory(dir)) {
    PLOG(ERROR) << "Failed to create " << dir;
    return false;
  }
  if (!platform->Mount(base::FilePath(kMountSource), dir, kMountType,
                       kMountFlags, kMountOptions)) {
    PLOG(ERROR) << "Failed to mount tmpfs at " << dir;
    // Remove the empty directory so initialization can be retried later.
    platform->DeleteFile(dir);
    return false;
  }
  if (!platform->Mount(base::FilePath(), dir, "", MS_SHARED, "")) {
    PLOG(ERROR) << "Failed to mark mount shared at " << dir;
    // Unmount and delete the directory so both mounts can be retried later.
    if (!platform->Unmount(dir, /*lazy=*/false, /*was_busy=*/nullptr)) {
      PLOG(ERROR) << "Failed to unmount " << dir;
      return false;
    }
    platform->DeleteFile(dir);
    return false;
  }
  return true;
}

bool InitMountBaseUnderRoot(libstorage::Platform* platform,
                            const base::FilePath& root) {
  std::string_view rel(kImageloaderMountBase);
  while (!rel.empty() && rel.front() == '/') {
    rel.remove_prefix(1);
  }
  return InitMountBase(platform, root.Append(rel));
}

}  // namespace imageloader
