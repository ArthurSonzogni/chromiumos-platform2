// Copyright 2012 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CRYPTOHOME_LOCKBOX_CACHE_H_
#define CRYPTOHOME_LOCKBOX_CACHE_H_

#include <base/files/file_path.h>
#include <base/logging.h>
#include <libstorage/platform/platform.h>
#include <policy/device_policy_impl.h>

namespace cryptohome {

// Verify the lockbox contents at |lockbox_path| against the NVRAM space
// contents at |nvram_path| and write the lockbox contents to |cache_path| upon
// successful verification. Return value indicates verification status.
[[nodiscard]] bool CacheLockbox(libstorage::Platform* platform,
                                const base::FilePath& nvram_path,
                                const base::FilePath& lockbox_path,
                                const base::FilePath& cache_path);

// Same as CacheLockbox(), but uses |device_policy| instead of a
// default-constructed DevicePolicyImpl during restore.
[[nodiscard]] bool CacheLockboxForTesting(
    libstorage::Platform* platform,
    const base::FilePath& nvram_path,
    const base::FilePath& lockbox_path,
    const base::FilePath& cache_path,
    policy::DevicePolicyImpl& device_policy);

}  // namespace cryptohome

#endif  // CRYPTOHOME_LOCKBOX_CACHE_H_
