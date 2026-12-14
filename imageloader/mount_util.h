// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef IMAGELOADER_MOUNT_UTIL_H_
#define IMAGELOADER_MOUNT_UTIL_H_

#include <base/files/file_path.h>
#include <brillo/brillo_export.h>

namespace libstorage {
class Platform;
}

namespace imageloader {

// Creates and mounts |mount_base| (typically kImageloaderMountBase, i.e.
// /run/imageloader) as a shared tmpfs if it does not already exist. On mount
// failure, cleans up the directory (unmounting first if needed) so
// initialization can be retried later.
BRILLO_EXPORT bool InitMountBase(libstorage::Platform* platform,
                                 const base::FilePath& mount_base);

// Same as InitMountBase(), deriving the mount point from kImageloaderMountBase
// under |root| (e.g. for chromeos_startup, where unit tests use a fake root).
BRILLO_EXPORT bool InitMountBaseUnderRoot(libstorage::Platform* platform,
                                          const base::FilePath& root);

}  // namespace imageloader

#endif  // IMAGELOADER_MOUNT_UTIL_H_
