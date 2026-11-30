// Copyright 2021 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "dlp/fanotify_reader_thread.h"

#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/fanotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "base/check.h"
#include "base/logging.h"
#include "base/memory/scoped_refptr.h"
#include "base/posix/eintr_wrapper.h"
#include "base/task/sequenced_task_runner.h"
#include "base/threading/platform_thread.h"
#include "dlp/dlp_metrics.h"

namespace {

// Kill the daemon if not responding in 10 second.
constexpr base::TimeDelta kWatchdogTimeout = base::Milliseconds(10000);
constexpr char kWatchdogName[] = "DLP daemon";

// Converts a statx_timestamp struct to time_t.
time_t ConvertStatxTimestampToTimeT(const struct statx_timestamp& sts) {
  struct timespec ts;
  ts.tv_sec = sts.tv_sec;
  ts.tv_nsec = sts.tv_nsec;
  return base::Time::FromTimeSpec(ts).ToTimeT();
}

}  // namespace

namespace dlp {

FanotifyReaderThread::FanotifyReplyWatchdog::FanotifyReplyWatchdog()
    : watchdog_(kWatchdogTimeout, kWatchdogName, /*enabled=*/true, this) {}
FanotifyReaderThread::FanotifyReplyWatchdog::~FanotifyReplyWatchdog() = default;

void FanotifyReaderThread::FanotifyReplyWatchdog::Arm() {
  watchdog_.Arm();
}

void FanotifyReaderThread::FanotifyReplyWatchdog::Disarm() {
  watchdog_.Disarm();
}

void FanotifyReaderThread::FanotifyReplyWatchdog::Alarm() {
  LOG(ERROR) << "DLP thread hang, watchdog triggered, exiting abnormally";
  _exit(2);
}

FanotifyReaderThread::FanotifyReaderThread(
    scoped_refptr<base::SequencedTaskRunner> parent_task_runner,
    base::WeakPtr<Delegate> delegate)
    : parent_task_runner_(std::move(parent_task_runner)), delegate_(delegate) {
  CHECK(delegate_);
  CHECK(parent_task_runner_->RunsTasksInCurrentSequence());
}

FanotifyReaderThread::~FanotifyReaderThread() {
  Stop();
}

void FanotifyReaderThread::StartThread(int fanotify_fd) {
  CHECK(parent_task_runner_->RunsTasksInCurrentSequence());
  fanotify_fd_ = fanotify_fd;
  stop_fd_.reset(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
  PCHECK(stop_fd_.is_valid());

  CHECK(base::PlatformThread::Create(0, this, &handle_));
}

void FanotifyReaderThread::Stop() {
  CHECK(parent_task_runner_->RunsTasksInCurrentSequence());
  if (handle_.is_null()) {
    return;
  }
  uint64_t val = 1;
  if (HANDLE_EINTR(write(stop_fd_.get(), &val, sizeof(val))) < 0 &&
      errno != EAGAIN) {
    PLOG(WARNING) << "Failed to signal fanotify reader stop fd";
  }
  base::PlatformThread::Join(handle_);
  handle_ = base::PlatformThreadHandle();
  stop_fd_.reset();
}

void FanotifyReaderThread::ThreadMain() {
  CHECK(!parent_task_runner_->RunsTasksInCurrentSequence());
  base::PlatformThread::SetName("fanotify_reader");

  RunLoop();

  // TODO(poromov): Gracefully stop the thread and notify.
}

void FanotifyReaderThread::RunLoop() {
  CHECK(!parent_task_runner_->RunsTasksInCurrentSequence());

  CHECK_LE(0, fanotify_fd_);
  CHECK_GT(FD_SETSIZE, fanotify_fd_);
  CHECK_LE(0, stop_fd_.get());
  CHECK_GT(FD_SETSIZE, stop_fd_.get());
  const int nfds = std::max(fanotify_fd_, stop_fd_.get()) + 1;

  // Set constant large buffer size per fanotify man page recommendations.
  char buffer[4096];
  while (true) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fanotify_fd_, &rfds);
    FD_SET(stop_fd_.get(), &rfds);

    // Wait until fanotify events are available or Stop() is signaled.
    int select_result =
        HANDLE_EINTR(select(nfds, &rfds, nullptr, nullptr, nullptr));
    if (select_result < 0) {
      PLOG(WARNING) << "select failed";
      ForwardUMAErrorToParentThread(FanotifyError::kSelectError);
      return;
    }
    if (FD_ISSET(stop_fd_.get(), &rfds)) {
      return;
    }
    if (!FD_ISSET(fanotify_fd_, &rfds)) {
      continue;
    }

    ssize_t bytes_read =
        HANDLE_EINTR(read(fanotify_fd_, buffer, sizeof(buffer)));
    if (bytes_read <= 0) {
      PLOG_IF(WARNING, bytes_read < 0)
          << "read from fanotify fd failed, possibly exiting";
      // Not reporting UMA because the parent object might already be deleted.
      return;
    }

    fanotify_event_metadata* metadata =
        reinterpret_cast<fanotify_event_metadata*>(&buffer[0]);
    for (; FAN_EVENT_OK(metadata, bytes_read);
         metadata = FAN_EVENT_NEXT(metadata, bytes_read)) {
      if (metadata->vers != FANOTIFY_METADATA_VERSION) {
        LOG(ERROR) << "mismatch of fanotify metadata version";
        ForwardUMAErrorToParentThread(FanotifyError::kMetadataMismatchError);
        return;
      }
      if (metadata->mask & FAN_OPEN_PERM) {
        if (metadata->fd < 0) {
          LOG(ERROR) << "invalid file descriptor for OPEN_PERM event";
          ForwardUMAErrorToParentThread(
              FanotifyError::kInvalidFileDescriptorError);
          continue;
        }
        base::ScopedFD fd(metadata->fd);
        struct statx st;
        if (statx(fd.get(), "", AT_EMPTY_PATH, STATX_INO | STATX_BTIME, &st)) {
          PLOG(ERROR) << "statx failed";
          ForwardUMAErrorToParentThread(FanotifyError::kFstatError);
          AllowRequest(fd.get());
          continue;
        }

        if (!(st.stx_mask & STATX_BTIME) || !(st.stx_mask & STATX_INO)) {
          PLOG(ERROR) << "statx failed";
          ForwardUMAErrorToParentThread(FanotifyError::kFstatError);
          AllowRequest(fd.get());
          continue;
        }
        // If the request is not replied on time, the watchdog will restart
        // the daemon.
        std::unique_ptr<FanotifyReplyWatchdog> watchdog =
            std::make_unique<FanotifyReplyWatchdog>();
        watchdog->Arm();
        parent_task_runner_->PostTask(
            FROM_HERE,
            base::BindOnce(&Delegate::OnFileOpenRequested, delegate_,
                           st.stx_ino,
                           ConvertStatxTimestampToTimeT(st.stx_btime),
                           metadata->pid, std::move(fd), std::move(watchdog)));
      } else if (metadata->mask & FAN_DELETE_SELF) {
        struct file_handle* file_handle;
        struct fanotify_event_info_fid* fid;
        fid = (struct fanotify_event_info_fid*)(metadata + 1);
        if (fid->hdr.info_type != FAN_EVENT_INFO_TYPE_FID) {
          LOG(ERROR) << "expected FID type DELETE_SELF event";
          ForwardUMAErrorToParentThread(
              FanotifyError::kUnexpectedEventInfoTypeError);
          continue;
        }

        file_handle = (struct file_handle*)fid->handle;
        uint32_t* handle = reinterpret_cast<uint32_t*>(file_handle->f_handle);
        if (file_handle->handle_type != /*FILEID_INO32_GEN=*/1) {
          LOG(ERROR) << "unexpected file_handle type: "
                     << file_handle->handle_type;
          ForwardUMAErrorToParentThread(
              FanotifyError::kUnexpectedFileHandleTypeError);
          continue;
        }
        parent_task_runner_->PostTask(
            FROM_HERE,
            base::BindOnce(&Delegate::OnFileDeleted, delegate_, handle[0]));
      } else {
        LOG(WARNING) << "unexpected fanotify event: " << metadata->mask;
        ForwardUMAErrorToParentThread(FanotifyError::kUnknownError);
      }
    }
  }
}

void FanotifyReaderThread::ForwardUMAErrorToParentThread(FanotifyError error) {
  parent_task_runner_->PostTask(
      FROM_HERE, base::BindOnce(&Delegate::OnFanotifyError, delegate_, error));
}

void FanotifyReaderThread::AllowRequest(int fd) {
  struct fanotify_response response = {};
  response.fd = fd;
  response.response = FAN_ALLOW;
  HANDLE_EINTR(write(fanotify_fd_, &response, sizeof(response)));
}

}  // namespace dlp
