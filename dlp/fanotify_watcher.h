// Copyright 2021 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef DLP_FANOTIFY_WATCHER_H_
#define DLP_FANOTIFY_WATCHER_H_

#include <map>
#include <memory>

#include "base/files/file_path.h"
#include "base/files/scoped_file.h"
#include "base/functional/callback.h"
#include "base/memory/scoped_refptr.h"
#include "base/memory/weak_ptr.h"
#include "base/task/sequenced_task_runner.h"
#include "dlp/dlp_metrics.h"
#include "dlp/fanotify_reader_thread.h"
#include "dlp/file_id.h"

namespace dlp {

// Interacts with fanotify API to process file access events.
// Starts to listen to the events immediately on both file descriptors,
// but allows all OPEN_PERM requests unless |active_| is being set.
class FanotifyWatcher : public FanotifyReaderThread::Delegate {
 public:
  class Delegate {
   public:
    virtual void ProcessFileOpenRequest(
        FileId id, int pid, base::OnceCallback<void(bool)> callback) = 0;

    virtual void OnFileDeleted(ino64_t inode) = 0;

    virtual void OnFanotifyError(FanotifyError error) = 0;
  };

  FanotifyWatcher(base::WeakPtr<Delegate> delegate,
                  int fanotify_perm_fd,
                  int fanotify_notif_fd);
  ~FanotifyWatcher() override;
  FanotifyWatcher(const FanotifyWatcher&) = delete;
  FanotifyWatcher& operator=(const FanotifyWatcher&) = delete;

  // Start to listen to DELETE_SELF event for the file on |path|.
  void AddFileDeleteWatch(const base::FilePath& path);

  // If |active| is true, starts processing of OPEN_PERM requests, otherwise
  // sets to always allow them.
  void SetActive(bool active);
  bool IsActive() const;

 private:
  friend class FanotifyWatcherTest;

  // FanotifyReaderThread::Delegate overrides:
  void OnFileOpenRequested(
      ino_t inode,
      time_t crtime,
      int pid,
      base::ScopedFD fd,
      std::unique_ptr<FanotifyReaderThread::FanotifyReplyWatchdog> watchdog)
      override;
  void OnFileDeleted(ino_t inode) override;
  void OnFanotifyError(FanotifyError error) override;

  void OnRequestProcessed(
      base::ScopedFD fd,
      std::unique_ptr<FanotifyReaderThread::FanotifyReplyWatchdog> watchdog,
      bool allowed);

  scoped_refptr<base::SequencedTaskRunner> task_runner_;

  bool active_ = false;

  base::WeakPtrFactory<FanotifyReaderThread::Delegate> weak_factory_{this};

  // We need two sets of fanotify file descriptors and thread so that one of
  // them identifies objects by file handles (FAN_CLASS_NOTIF) and another
  // identifies objects by file descriptors (FAN_CLASS_CONTENT).
  //
  // Each reader thread must be stopped and joined before its FD is closed (so
  // no kernel file ref remains in select() and no worker thread can reuse the
  // FD while RunLoop() is active). Additionally, the FAN_CLASS_CONTENT thread
  // and FD must be torn down completely before FAN_CLASS_NOTIF so perm_group's
  // fanotify_release() wakes all permission waiters before notif_group enters
  // fsnotify_destroy_group() (b/402438326).
  base::ScopedFD fanotify_fh_events_fd_;
  FanotifyReaderThread fh_events_thread_;
  base::ScopedFD fanotify_fd_events_fd_;
  FanotifyReaderThread fd_events_thread_;

  base::OnceClosure on_perm_fd_closed_for_testing_;

  base::WeakPtr<Delegate> delegate_;
};

}  // namespace dlp

#endif  // DLP_FANOTIFY_WATCHER_H_
