// Copyright 2021 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "dlp/fanotify_watcher.h"

#include <poll.h>
#include <sys/fanotify.h>
#include <sys/socket.h>

#include <memory>
#include <utility>

#include "base/files/file.h"
#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/files/scoped_file.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/callback.h"
#include "base/posix/eintr_wrapper.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dlp {

namespace {
constexpr int kInode = 1;
constexpr time_t kCrtime = 2;
constexpr int kPid = 3;

class MockWatchdog : public FanotifyReaderThread::FanotifyReplyWatchdog {
 public:
  MockWatchdog() = default;
  ~MockWatchdog() override = default;

  MOCK_METHOD(void, Arm, (), (override));
  MOCK_METHOD(void, Disarm, (), (override));
};

}  // namespace

class FanotifyWatcherTest : public ::testing::Test,
                            public FanotifyWatcher::Delegate {
 public:
  FanotifyWatcherTest() = default;
  FanotifyWatcherTest(const FanotifyWatcherTest&) = delete;
  FanotifyWatcherTest& operator=(const FanotifyWatcherTest&) = delete;
  ~FanotifyWatcherTest() override = default;

  void SetUp() override {
    ASSERT_TRUE(temp_dir_.CreateUniqueTempDir());
    ASSERT_TRUE(base::CreatePipe(&perm_fd_out_, &perm_fd_in_));
    watcher_ = std::make_unique<FanotifyWatcher>(weak_factory_.GetWeakPtr(),
                                                 perm_fd_in_.release(),
                                                 /*fanotify_notif_fd=*/-1);
  }

  void ProcessFileOpenRequest(
      FileId id, int pid, base::OnceCallback<void(bool)> callback) override {
    EXPECT_EQ(id.first, kInode);
    EXPECT_EQ(id.second, kCrtime);
    EXPECT_EQ(pid, kPid);
    counter_++;
    std::move(callback).Run(file_open_allowed_);
  }

  void OnFileDeleted(ino64_t inode) override {
    // Not expected to be called.
    FAIL();
  };

  void OnFanotifyError(FanotifyError error) override {
    // Not expected to be called.
    FAIL();
  };

  bool SimulateFileOpen(int expected_counter) {
    base::FilePath temp_file;
    base::ScopedFD file_fd = base::CreateAndOpenFdForTemporaryFileInDir(
        temp_dir_.GetPath(), /*name_prefix=*/{}, &temp_file);
    const int fd = file_fd.get();
    auto watchdog = std::make_unique<MockWatchdog>();
    EXPECT_CALL(*watchdog.get(), Disarm());
    watcher_->OnFileOpenRequested(kInode, kCrtime, kPid, std::move(file_fd),
                                  std::move(watchdog));
    EXPECT_EQ(counter_, expected_counter);

    struct fanotify_response response = {};
    HANDLE_EINTR(read(perm_fd_out_.get(), &response, sizeof(response)));
    EXPECT_EQ(response.fd, fd);
    return response.response == FAN_ALLOW;
  }

 protected:
  base::WeakPtr<FanotifyWatcher::Delegate> GetDelegateWeakPtr() {
    return weak_factory_.GetWeakPtr();
  }

  void SetOnPermFdClosed(base::OnceClosure callback) {
    watcher_->on_perm_fd_closed_for_testing_ = std::move(callback);
  }

  base::test::SingleThreadTaskEnvironment task_environment_;
  bool file_open_allowed_ = true;
  std::unique_ptr<FanotifyWatcher> watcher_;

 private:
  uint32_t counter_ = 0;
  base::ScopedTempDir temp_dir_;
  base::ScopedFD perm_fd_in_, perm_fd_out_;

  base::WeakPtrFactory<FanotifyWatcher::Delegate> weak_factory_{this};
};

TEST_F(FanotifyWatcherTest, FileOpen) {
  int requests_counter = 0;
  file_open_allowed_ = true;

  // Allowed when not active.
  EXPECT_TRUE(SimulateFileOpen(requests_counter));

  // Allowed when processed.
  watcher_->SetActive(true);
  requests_counter++;
  EXPECT_TRUE(SimulateFileOpen(requests_counter));

  // Allowed when disactivated.
  watcher_->SetActive(false);
  EXPECT_TRUE(SimulateFileOpen(requests_counter));

  // Not allowed when processed.
  file_open_allowed_ = false;
  watcher_->SetActive(true);
  requests_counter++;
  EXPECT_FALSE(SimulateFileOpen(requests_counter));

  // Allowed when disactivated again.
  watcher_->SetActive(false);
  EXPECT_TRUE(SimulateFileOpen(requests_counter));
}

TEST_F(FanotifyWatcherTest, DestructionClosesPermFdBeforeNotifFd) {
  watcher_.reset();

  int perm_raw[2] = {-1, -1};
  int notif_raw[2] = {-1, -1};
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, perm_raw), 0);
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, notif_raw), 0);
  base::ScopedFD perm_watcher_fd(perm_raw[0]);
  base::ScopedFD perm_peer_fd(perm_raw[1]);
  base::ScopedFD notif_watcher_fd(notif_raw[0]);
  base::ScopedFD notif_peer_fd(notif_raw[1]);

  watcher_ = std::make_unique<FanotifyWatcher>(GetDelegateWeakPtr(),
                                               perm_watcher_fd.release(),
                                               notif_watcher_fd.release());

  bool callback_ran = false;
  SetOnPermFdClosed(base::BindLambdaForTesting([&]() {
    callback_ran = true;
    // The permission reader thread must already be joined and its FD's final
    // kernel file reference released (signaled via POLLHUP to the peer) before
    // the notification FD is closed.
    struct pollfd perm_pfd = {
        .fd = perm_peer_fd.get(), .events = POLLIN, .revents = 0};
    EXPECT_EQ(HANDLE_EINTR(poll(&perm_pfd, 1, /*timeout=*/0)), 1);
    EXPECT_NE(perm_pfd.revents & POLLHUP, 0);

    struct pollfd notif_pfd = {
        .fd = notif_peer_fd.get(), .events = POLLIN, .revents = 0};
    EXPECT_EQ(HANDLE_EINTR(poll(&notif_pfd, 1, /*timeout=*/0)), 0);
  }));

  watcher_.reset();
  EXPECT_TRUE(callback_ran);

  // After destruction completes, the notification FD must also be released.
  struct pollfd notif_pfd = {
      .fd = notif_peer_fd.get(), .events = POLLIN, .revents = 0};
  EXPECT_EQ(HANDLE_EINTR(poll(&notif_pfd, 1, /*timeout=*/0)), 1);
  EXPECT_NE(notif_pfd.revents & POLLHUP, 0);
}

}  // namespace dlp
