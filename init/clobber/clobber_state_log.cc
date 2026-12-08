// Copyright 2023 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "init/clobber/clobber_state_log.h"

#include <fcntl.h>

#include <string>

#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/files/scoped_file.h>
#include <base/logging.h>
#include <base/posix/eintr_wrapper.h>
#include <base/strings/strcat.h>
#include <base/strings/string_util.h>

namespace init {
namespace {

constexpr char kKmsgPath[] = "/dev/kmsg";
constexpr char kKmsgPrefix[] = "clobber-state: ";
// Linux /dev/kmsg rejects writes > 1024 bytes, and kernels < 6.3 with
// CONFIG_PRINTK_CALLER cap lines at 976 bytes; keep under both limits before
// appending '\n'.
constexpr size_t kMaxKmsgBytes = 960;

}  // namespace

void AppendToLog(const std::string_view& source, const std::string& contents) {
  if (!base::AppendToFile(base::FilePath(kClobberLogPath), contents)) {
    PLOG(ERROR) << "Appending " << source << " to clobber-state log failed";
  }
}

void LogToKmsg(const std::string& message) {
  base::ScopedFD fd(HANDLE_EINTR(open(kKmsgPath, O_WRONLY | O_CLOEXEC)));
  if (!fd.is_valid()) {
    return;
  }
  std::string payload = base::StrCat(
      {kKmsgPrefix, base::TrimWhitespaceASCII(message, base::TRIM_TRAILING)});
  if (payload.size() > kMaxKmsgBytes) {
    payload.resize(kMaxKmsgBytes);
  }
  payload.push_back('\n');
  // Best-effort diagnostic logging only.
  base::WriteFileDescriptor(fd.get(), payload);
}

}  // namespace init
