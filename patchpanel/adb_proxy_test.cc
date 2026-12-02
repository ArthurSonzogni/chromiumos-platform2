// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "patchpanel/adb_proxy.h"

#include <sys/socket.h>

#include <cstdint>
#include <memory>
#include <utility>

#include <base/files/scoped_file.h>
#include <base/memory/scoped_refptr.h>
#include <base/types/expected.h>
#include <chromeos/dbus/service_constants.h>
#include <dbus/dbus-protocol.h>
#include <dbus/error.h>
#include <dbus/message.h>
#include <dbus/mock_bus.h>
#include <dbus/mock_object_proxy.h>
#include <dbus/object_path.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "patchpanel/ipc.h"

using testing::_;
using testing::Invoke;
using testing::Mock;
using testing::NiceMock;
using testing::Return;

namespace patchpanel {
namespace {

base::expected<std::unique_ptr<dbus::Response>, dbus::Error>
CreateAdbSideloadResponse(dbus::MethodCall* method_call, bool enabled) {
  EXPECT_EQ(method_call->GetInterface(),
            login_manager::kSessionManagerInterface);
  EXPECT_EQ(method_call->GetMember(),
            login_manager::kSessionManagerQueryAdbSideload);
  method_call->SetSerial(1);
  auto response = dbus::Response::FromMethodCall(method_call);
  dbus::MessageWriter writer(response.get());
  writer.AppendBool(enabled);
  return base::ok(std::move(response));
}

SubprocessMessage MakeGuestMessage(GuestMessage::GuestType type,
                                   GuestMessage::GuestEvent event,
                                   uint32_t cid = 0) {
  SubprocessMessage root;
  auto* guest = root.mutable_control_message()->mutable_guest_message();
  guest->set_type(type);
  guest->set_event(event);
  if (cid != 0) {
    guest->set_arcvm_vsock_cid(cid);
  }
  return root;
}

class AdbProxyTest : public testing::Test {
 protected:
  void SetUp() override {
    ON_CALL(*mock_bus_, GetObjectProxy)
        .WillByDefault(Return(mock_proxy_.get()));
    int sv[2] = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv), 0);
    peer_fd_.reset(sv[0]);
    control_fd_.reset(sv[1]);
  }

  std::unique_ptr<AdbProxy> NewProxy(bool dev_mode_enabled) {
    return AdbProxy::CreateForTesting(std::move(control_fd_), mock_bus_,
                                      /*listen_port=*/0, dev_mode_enabled);
  }

  scoped_refptr<NiceMock<dbus::MockBus>> mock_bus_{
      new NiceMock<dbus::MockBus>{dbus::Bus::Options{}}};
  scoped_refptr<NiceMock<dbus::MockObjectProxy>> mock_proxy_{
      new NiceMock<dbus::MockObjectProxy>(
          mock_bus_.get(), "interface", dbus::ObjectPath("/path"))};

  base::ScopedFD peer_fd_;
  base::ScopedFD control_fd_;
};

TEST_F(AdbProxyTest, ListenInDevMode) {
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _)).Times(0);

  auto proxy = NewProxy(/*dev_mode_enabled=*/true);
  EXPECT_FALSE(proxy->IsListeningForTesting());

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::ARC_VM, GuestMessage::START, /*cid=*/32));
  EXPECT_TRUE(proxy->IsListeningForTesting());

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::ARC_VM, GuestMessage::STOP, /*cid=*/32));
  EXPECT_FALSE(proxy->IsListeningForTesting());
}

TEST_F(AdbProxyTest, DoesNotListenWhenDevModeAndSideloadDisabled) {
  // Construction must not query D-Bus.
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _)).Times(0);
  auto proxy = NewProxy(/*dev_mode_enabled=*/false);
  EXPECT_FALSE(proxy->IsListeningForTesting());
  Mock::VerifyAndClearExpectations(mock_proxy_.get());

  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/false);
      }));

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::ARC_VM, GuestMessage::START, /*cid=*/32));
  EXPECT_FALSE(proxy->IsListeningForTesting());
}

TEST_F(AdbProxyTest, ListenWhenSideloadEnabledAndCached) {
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/true);
      }));

  auto proxy = NewProxy(/*dev_mode_enabled=*/false);

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::ARC_VM, GuestMessage::START, /*cid=*/32));
  EXPECT_TRUE(proxy->IsListeningForTesting());

  // Stop and restart ARCVM; cached enabled status is reused without another
  // D-Bus query.
  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::ARC_VM, GuestMessage::STOP, /*cid=*/32));
  EXPECT_FALSE(proxy->IsListeningForTesting());

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::ARC_VM, GuestMessage::START, /*cid=*/33));
  EXPECT_TRUE(proxy->IsListeningForTesting());
}

TEST_F(AdbProxyTest, ListenWhenSideloadEnabledAfterArcStartAndTerminaStart) {
  // Simulate mini-ARCVM starting before pre-login confirmation: ARC_VM START
  // sees false, then TERMINA_VM START re-queries and observes true.
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/false);
      }))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/true);
      }));

  auto proxy = NewProxy(/*dev_mode_enabled=*/false);

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::ARC_VM, GuestMessage::START, /*cid=*/32));
  EXPECT_FALSE(proxy->IsListeningForTesting());

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::TERMINA_VM, GuestMessage::START));
  EXPECT_TRUE(proxy->IsListeningForTesting());
}

TEST_F(AdbProxyTest, ListenWhenSideloadEnabledAfterArcStartAndBruschettaStart) {
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/false);
      }))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/true);
      }));

  auto proxy = NewProxy(/*dev_mode_enabled=*/false);

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::ARC_VM, GuestMessage::START, /*cid=*/32));
  EXPECT_FALSE(proxy->IsListeningForTesting());

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::BRUSCHETTA_VM, GuestMessage::START));
  EXPECT_TRUE(proxy->IsListeningForTesting());
}

TEST_F(AdbProxyTest, DoesNotListenOnCrosVmStartWithoutArc) {
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _)).Times(0);

  auto proxy = NewProxy(/*dev_mode_enabled=*/false);

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::TERMINA_VM, GuestMessage::START));
  EXPECT_FALSE(proxy->IsListeningForTesting());

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::BRUSCHETTA_VM, GuestMessage::START));
  EXPECT_FALSE(proxy->IsListeningForTesting());
}

TEST_F(AdbProxyTest, ListenAfterTransientDbusFailure) {
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Return(base::unexpected(
          dbus::Error(DBUS_ERROR_NO_REPLY, "Transient error"))))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/true);
      }));

  auto proxy = NewProxy(/*dev_mode_enabled=*/false);

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::ARC_VM, GuestMessage::START, /*cid=*/32));
  EXPECT_FALSE(proxy->IsListeningForTesting());

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::TERMINA_VM, GuestMessage::START));
  EXPECT_TRUE(proxy->IsListeningForTesting());
}

TEST_F(AdbProxyTest, HandlesMalformedDbusResponse) {
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Invoke(
          [](dbus::MethodCall* method_call, int)
              -> base::expected<std::unique_ptr<dbus::Response>, dbus::Error> {
            method_call->SetSerial(1);
            return base::ok(dbus::Response::FromMethodCall(method_call));
          }))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/true);
      }));

  auto proxy = NewProxy(/*dev_mode_enabled=*/false);

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::ARC_VM, GuestMessage::START, /*cid=*/32));
  EXPECT_FALSE(proxy->IsListeningForTesting());

  proxy->OnGuestMessageForTesting(
      MakeGuestMessage(GuestMessage::TERMINA_VM, GuestMessage::START));
  EXPECT_TRUE(proxy->IsListeningForTesting());
}

}  // namespace
}  // namespace patchpanel
