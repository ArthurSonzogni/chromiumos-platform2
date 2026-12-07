/*
 * Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "hal/ip/camera_hal.h"

#include <unistd.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <base/files/scoped_file.h>
#include <base/task/single_thread_task_runner.h>
#include <base/test/task_environment.h>
#include <base/threading/thread.h>
#include <brillo/errors/error.h>
#include <dbus/mock_bus.h>
#include <dbus/mock_object_proxy.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <mojo/core/embedder/embedder.h>
#include <mojo/core/embedder/scoped_ipc_support.h>

#include "dbus_proxies/dbus-proxy-mocks.h"

namespace cros {

using ::org::chromium::IpPeripheralService::CameraDetectorProxyMock;
using ::testing::_;
using ::testing::Return;
using ::testing::StrictMock;

class CameraHalTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    mojo::core::Init(mojo::core::Configuration{.is_broker_process = true});
  }

  void SetUp() override {
    ASSERT_TRUE(mojo_io_thread_.StartWithOptions(
        base::Thread::Options(base::MessagePumpType::IO, 0)));
    ipc_support_ = std::make_unique<mojo::core::ScopedIPCSupport>(
        mojo_io_thread_.task_runner(),
        mojo::core::ScopedIPCSupport::ShutdownPolicy::FAST);

    mock_bus_ = base::MakeRefCounted<dbus::MockBus>(dbus::Bus::Options{});
    mock_object_proxy_ = base::MakeRefCounted<dbus::MockObjectProxy>(
        mock_bus_.get(), "org.chromium.IpPeripheralService",
        dbus::ObjectPath("/org/chromium/IpPeripheralService"));

    auto proxy = std::make_unique<StrictMock<CameraDetectorProxyMock>>();
    mock_proxy_ = proxy.get();

    EXPECT_CALL(*mock_proxy_, GetObjectProxy())
        .WillOnce(Return(mock_object_proxy_.get()));
    EXPECT_CALL(*mock_object_proxy_, SetNameOwnerChangedCallback(_))
        .WillOnce([this](dbus::ObjectProxy::NameOwnerChangedCallback cb) {
          name_owner_changed_cb_ = std::move(cb);
        });
    EXPECT_CALL(*mock_object_proxy_, WaitForServiceToBeAvailable(_))
        .WillOnce(
            [this](dbus::ObjectProxy::WaitForServiceToBeAvailableCallback cb) {
              service_available_cb_ = std::move(cb);
            });

    hal_ = std::make_unique<CameraHal>();
    hal_->ipc_task_runner_ = base::SingleThreadTaskRunner::GetCurrentDefault();
    hal_->initialized_.Set();
    hal_->InitWithProxyOnIpcThread(std::move(proxy));
  }

  void TearDown() override {
    if (hal_) {
      hal_->TearDown();
      hal_.reset();
    }
    remote_fds_.clear();
    ipc_support_.reset();
    mojo_io_thread_.Stop();
  }

  void ExpectBootstrapSuccess(int times = 1) {
    EXPECT_CALL(*mock_proxy_, BootstrapMojoConnectionAsync(_, _, _, _))
        .Times(times)
        .WillRepeatedly([this](const base::ScopedFD& handle,
                               base::OnceCallback<void()> success_cb,
                               base::OnceCallback<void(brillo::Error*)>, int) {
          ASSERT_TRUE(handle.is_valid());
          remote_fds_.emplace_back(dup(handle.get()));
          std::move(success_cb).Run();
        });
  }

  bool IsDetectorBound() const { return hal_->detector_.is_bound(); }
  bool IsRetryTimerRunning() const {
    return hal_->bootstrap_retry_timer_.IsRunning();
  }
  void TriggerConnectionError() { hal_->OnConnectionError(); }

  base::test::TaskEnvironment task_environment_{
      base::test::TaskEnvironment::TimeSource::MOCK_TIME};
  base::Thread mojo_io_thread_{"CameraHalTestMojoIO"};
  std::unique_ptr<mojo::core::ScopedIPCSupport> ipc_support_;

  scoped_refptr<dbus::MockBus> mock_bus_;
  scoped_refptr<dbus::MockObjectProxy> mock_object_proxy_;
  StrictMock<CameraDetectorProxyMock>* mock_proxy_ = nullptr;
  dbus::ObjectProxy::NameOwnerChangedCallback name_owner_changed_cb_;
  dbus::ObjectProxy::WaitForServiceToBeAvailableCallback service_available_cb_;
  std::vector<base::ScopedFD> remote_fds_;
  std::unique_ptr<CameraHal> hal_;
};

TEST_F(CameraHalTest, ServiceAlreadyAvailableBootstrapsOnce) {
  ExpectBootstrapSuccess(1);

  std::move(service_available_cb_).Run(true);
  EXPECT_TRUE(IsDetectorBound());

  // Duplicate availability notification with empty old_owner should not
  // re-bootstrap while already connected.
  name_owner_changed_cb_.Run("", ":1.10");
  EXPECT_TRUE(IsDetectorBound());
}

TEST_F(CameraHalTest, EarlyBootRaceWaitsForNameOwnerChanged) {
  ExpectBootstrapSuccess(1);

  // Service starts after Init(): NameOwnerChanged fires before
  // WaitForServiceToBeAvailable callback runs.
  name_owner_changed_cb_.Run("", ":1.10");
  EXPECT_TRUE(IsDetectorBound());

  std::move(service_available_cb_).Run(true);
  EXPECT_TRUE(IsDetectorBound());
}

TEST_F(CameraHalTest, StopAndRestartReconnects) {
  ExpectBootstrapSuccess(2);

  std::move(service_available_cb_).Run(true);
  EXPECT_TRUE(IsDetectorBound());

  name_owner_changed_cb_.Run(":1.10", "");
  EXPECT_FALSE(IsDetectorBound());
  EXPECT_FALSE(IsRetryTimerRunning());

  name_owner_changed_cb_.Run("", ":1.11");
  EXPECT_TRUE(IsDetectorBound());
}

TEST_F(CameraHalTest, DirectOwnerReplacementReconnects) {
  ExpectBootstrapSuccess(2);

  std::move(service_available_cb_).Run(true);
  EXPECT_TRUE(IsDetectorBound());

  name_owner_changed_cb_.Run(":1.10", ":1.11");
  EXPECT_TRUE(IsDetectorBound());
}

TEST_F(CameraHalTest, BootstrapFailureRetriesWithBackoffAndCancelsOnLoss) {
  int attempts = 0;
  EXPECT_CALL(*mock_proxy_, BootstrapMojoConnectionAsync(_, _, _, _))
      .Times(3)
      .WillRepeatedly(
          [&attempts](const base::ScopedFD&, base::OnceCallback<void()>,
                      base::OnceCallback<void(brillo::Error*)> error_cb, int) {
            ++attempts;
            brillo::ErrorPtr err = brillo::Error::Create(
                FROM_HERE, "dbus", "org.freedesktop.DBus.Error.NoReply",
                "timeout");
            std::move(error_cb).Run(err.get());
          });

  std::move(service_available_cb_).Run(true);
  EXPECT_EQ(attempts, 1);
  EXPECT_FALSE(IsDetectorBound());
  EXPECT_TRUE(IsRetryTimerRunning());

  // First retry at 1s.
  task_environment_.FastForwardBy(base::Seconds(1));
  EXPECT_EQ(attempts, 2);
  EXPECT_TRUE(IsRetryTimerRunning());

  // Second retry backed off to 2s.
  task_environment_.FastForwardBy(base::Seconds(1));
  EXPECT_EQ(attempts, 2);
  task_environment_.FastForwardBy(base::Seconds(1));
  EXPECT_EQ(attempts, 3);
  EXPECT_TRUE(IsRetryTimerRunning());

  // Service loss cancels pending retry timer.
  name_owner_changed_cb_.Run(":1.10", "");
  EXPECT_FALSE(IsRetryTimerRunning());
  task_environment_.FastForwardBy(base::Seconds(10));
  EXPECT_EQ(attempts, 3);
}

TEST_F(CameraHalTest, ConnectionErrorRetriesWhileServiceAvailable) {
  base::OnceCallback<void()> second_success_cb;
  EXPECT_CALL(*mock_proxy_, BootstrapMojoConnectionAsync(_, _, _, _))
      .WillOnce([this](const base::ScopedFD& handle,
                       base::OnceCallback<void()> success_cb,
                       base::OnceCallback<void(brillo::Error*)>, int) {
        ASSERT_TRUE(handle.is_valid());
        remote_fds_.emplace_back(dup(handle.get()));
        std::move(success_cb).Run();
      })
      .WillOnce([this, &second_success_cb](
                    const base::ScopedFD& handle,
                    base::OnceCallback<void()> success_cb,
                    base::OnceCallback<void(brillo::Error*)>, int) {
        ASSERT_TRUE(handle.is_valid());
        remote_fds_.emplace_back(dup(handle.get()));
        second_success_cb = std::move(success_cb);
      });

  std::move(service_available_cb_).Run(true);
  EXPECT_TRUE(IsDetectorBound());

  TriggerConnectionError();
  EXPECT_FALSE(IsDetectorBound());
  EXPECT_TRUE(IsRetryTimerRunning());

  task_environment_.FastForwardBy(base::Seconds(1));
  ASSERT_TRUE(second_success_cb);
  EXPECT_FALSE(IsRetryTimerRunning());

  std::move(second_success_cb).Run();
  EXPECT_TRUE(IsDetectorBound());
  EXPECT_FALSE(IsRetryTimerRunning());
}

TEST_F(CameraHalTest, StaleBootstrapReplyAfterDisconnectIgnored) {
  base::OnceCallback<void()> pending_success_cb;
  EXPECT_CALL(*mock_proxy_, BootstrapMojoConnectionAsync(_, _, _, _))
      .WillOnce([&pending_success_cb](const base::ScopedFD&,
                                      base::OnceCallback<void()> success_cb,
                                      base::OnceCallback<void(brillo::Error*)>,
                                      int) {
        pending_success_cb = std::move(success_cb);
      });

  std::move(service_available_cb_).Run(true);
  ASSERT_TRUE(pending_success_cb);

  // Service vanishes while the async bootstrap call is in flight.
  name_owner_changed_cb_.Run(":1.10", "");

  // Late reply from the old owner must be ignored.
  std::move(pending_success_cb).Run();
  EXPECT_FALSE(IsDetectorBound());
}

TEST_F(CameraHalTest, TearDownInvalidatesPendingCallbacksAndRetryTimer) {
  EXPECT_CALL(*mock_proxy_, BootstrapMojoConnectionAsync(_, _, _, _))
      .WillOnce([](const base::ScopedFD&, base::OnceCallback<void()>,
                   base::OnceCallback<void(brillo::Error*)> error_cb,
                   int) { std::move(error_cb).Run(nullptr); });

  std::move(service_available_cb_).Run(true);
  EXPECT_TRUE(IsRetryTimerRunning());

  hal_->TearDown();
  EXPECT_FALSE(IsRetryTimerRunning());

  // Firing stored D-Bus callbacks after TearDown() must be a safe no-op.
  name_owner_changed_cb_.Run("", ":1.12");
  task_environment_.FastForwardBy(base::Seconds(5));
  EXPECT_FALSE(IsDetectorBound());
}

}  // namespace cros
