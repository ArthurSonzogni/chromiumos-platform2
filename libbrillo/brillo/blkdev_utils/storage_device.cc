// Copyright 2023 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "brillo/blkdev_utils/storage_device.h"

#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>

#include <string>
#include <string_view>
#include <vector>

#include <base/files/file.h>
#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/logging.h>
#include <base/strings/stringprintf.h>
#include <brillo/brillo_export.h>

namespace brillo {

bool StorageDevice::WipeBlkDev(const base::FilePath& device_path,
                               const uint64_t device_offset,
                               const uint64_t device_length,
                               bool run_physical_erasure,
                               bool discard) const {
  auto logical_erasure_ioctl_type = GetLogicalErasureIoctlType();
  std::vector<LogicalErasureIoctl> ioctl_types = {logical_erasure_ioctl_type};
  const auto discard_type = LogicalErasureIoctl::blkdiscard;
  if (discard && logical_erasure_ioctl_type != discard_type) {
    ioctl_types.push_back(discard_type);
  }

  for (const auto& ioctl_type : ioctl_types) {
    if (!LogicalErasure(device_path, device_offset, device_length,
                        ioctl_type)) {
      return false;
    }
  }

  if (run_physical_erasure) {
    return PhysicalErasure(device_path, device_length);
  }
  return true;
}

bool StorageDevice::ZeroBlockDevice(const base::FilePath& device_path,
                                    const uint64_t device_offset,
                                    const uint64_t device_length) const {
  return LogicalErasure(device_path, device_offset, device_length,
                        LogicalErasureIoctl::blkzeroout);
}

bool StorageDevice::ZeroBlockDevice(int fd,
                                    const uint64_t device_offset,
                                    const uint64_t device_length) const {
  return LogicalErasure(fd, device_offset, device_length,
                        LogicalErasureIoctl::blkzeroout,
                        base::StringPrintf("fd %d", fd));
}

bool StorageDevice::DiscardBlockDevice(const base::FilePath& device_path,
                                       const uint64_t device_offset,
                                       const uint64_t device_length) const {
  return LogicalErasure(device_path, device_offset, device_length,
                        LogicalErasureIoctl::blkdiscard);
}

bool StorageDevice::DiscardBlockDevice(int fd,
                                       const uint64_t device_offset,
                                       const uint64_t device_length) const {
  return LogicalErasure(fd, device_offset, device_length,
                        LogicalErasureIoctl::blkdiscard,
                        base::StringPrintf("fd %d", fd));
}

bool StorageDevice::SecureDiscardBlockDevice(
    const base::FilePath& device_path,
    const uint64_t device_offset,
    const uint64_t device_length) const {
  return LogicalErasure(device_path, device_offset, device_length,
                        LogicalErasureIoctl::blksecdiscard);
}

bool StorageDevice::SecureDiscardBlockDevice(
    int fd, const uint64_t device_offset, const uint64_t device_length) const {
  return LogicalErasure(fd, device_offset, device_length,
                        LogicalErasureIoctl::blksecdiscard,
                        base::StringPrintf("fd %d", fd));
}

LogicalErasureIoctl StorageDevice::GetLogicalErasureIoctlType() const {
  return LogicalErasureIoctl::blkzeroout;
}

bool StorageDevice::LogicalErasure(const base::FilePath& device_path,
                                   const uint64_t device_offset,
                                   const uint64_t device_length,
                                   LogicalErasureIoctl ioctl_type) const {
  base::File device(
      open(device_path.value().c_str(), O_CLOEXEC | O_WRONLY | O_SYNC));
  if (!device.IsValid()) {
    PLOG(ERROR) << "Failed to open " << device_path.value();
    return false;
  }

  return LogicalErasure(device.GetPlatformFile(), device_offset, device_length,
                        ioctl_type, device_path.value());
}

bool StorageDevice::LogicalErasure(int fd,
                                   const uint64_t device_offset,
                                   const uint64_t device_length,
                                   LogicalErasureIoctl ioctl_type,
                                   std::string_view device_label) const {
  if (fd < 0) {
    LOG(ERROR) << "Invalid file descriptor for " << device_label;
    return false;
  }

  std::string ioctl_str = LogicalErasureIoctlToString(ioctl_type);
  LOG(INFO) << "Wiping " << device_label << " from " << device_offset << " to "
            << (device_offset + device_length) << " with ioctl " << ioctl_str;
  uint64_t range[2] = {device_offset, device_length};
  int ioctl_ret = -1;
  switch (ioctl_type) {
    case LogicalErasureIoctl::blkdiscard:
      ioctl_ret = ioctl(fd, BLKDISCARD, &range);
      break;
    case LogicalErasureIoctl::blkzeroout:
      ioctl_ret = ioctl(fd, BLKZEROOUT, &range);
      break;
    case LogicalErasureIoctl::blksecdiscard:
      ioctl_ret = ioctl(fd, BLKSECDISCARD, &range);
      break;
  }
  if (ioctl_ret) {
    if (errno == ENOTTY || errno == EOPNOTSUPP || errno == ENOTSUP) {
      LOG(INFO) << ioctl_str << " is not supported on " << device_label;
    } else {
      PLOG(ERROR) << "Wiping with " << ioctl_str << " failed on "
                  << device_label;
    }
    return false;
  }
  return true;
}

bool StorageDevice::SupportPhysicalErasure() const {
  return false;
}

bool StorageDevice::PhysicalErasure(const base::FilePath& device_path,
                                    const uint64_t device_length) const {
  LOG(INFO) << "Device does not support physical erasure.";
  return false;
}

std::string LogicalErasureIoctlToString(LogicalErasureIoctl ioctl_type) {
  switch (ioctl_type) {
    case LogicalErasureIoctl::blkdiscard:
      return "BLKDISCARD";
    case LogicalErasureIoctl::blkzeroout:
      return "BLKZEROOUT";
    case LogicalErasureIoctl::blksecdiscard:
      return "BLKSECDISCARD";
  }
}

}  // namespace brillo
