// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "patchpanel/patchpanel_adaptor.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <base/memory/scoped_refptr.h>
#include <base/types/expected.h>
#include <brillo/errors/error.h>
#include <dbus/dbus-protocol.h>
#include <dbus/error.h>
#include <dbus/message.h>
#include <dbus/mock_bus.h>
#include <dbus/mock_object_proxy.h>
#include <dbus/object_path.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

using testing::_;
using testing::Invoke;
using testing::Return;

namespace patchpanel {
namespace {

std::unique_ptr<dbus::Response> CreateCredentialsResponse(
    dbus::MethodCall* method_call,
    std::optional<uint32_t> uid,
    std::optional<std::vector<uint8_t>> security_label_bytes) {
  method_call->SetSerial(1);
  std::unique_ptr<dbus::Response> response =
      dbus::Response::FromMethodCall(method_call);
  dbus::MessageWriter writer(response.get());
  dbus::MessageWriter array_writer(nullptr);
  writer.OpenArray("{sv}", &array_writer);

  // Include an unrelated key to verify unknown credential entries are ignored.
  {
    dbus::MessageWriter entry_writer(nullptr);
    array_writer.OpenDictEntry(&entry_writer);
    entry_writer.AppendString("ProcessID");
    entry_writer.AppendVariantOfUint32(12345);
    array_writer.CloseContainer(&entry_writer);
  }

  if (uid.has_value()) {
    dbus::MessageWriter entry_writer(nullptr);
    array_writer.OpenDictEntry(&entry_writer);
    entry_writer.AppendString("UnixUserID");
    entry_writer.AppendVariantOfUint32(*uid);
    array_writer.CloseContainer(&entry_writer);
  }

  if (security_label_bytes.has_value()) {
    dbus::MessageWriter entry_writer(nullptr);
    array_writer.OpenDictEntry(&entry_writer);
    entry_writer.AppendString("LinuxSecurityLabel");
    dbus::MessageWriter variant_writer(nullptr);
    entry_writer.OpenVariant("ay", &variant_writer);
    variant_writer.AppendArrayOfBytes(*security_label_bytes);
    entry_writer.CloseContainer(&variant_writer);
    array_writer.CloseContainer(&entry_writer);
  }

  writer.CloseContainer(&array_writer);
  return response;
}

std::vector<uint8_t> ToNulTerminatedBytes(const std::string& label) {
  std::vector<uint8_t> bytes(label.begin(), label.end());
  bytes.push_back('\0');
  return bytes;
}

}  // namespace

class PatchpanelAdaptorTest : public testing::Test {
 public:
  PatchpanelAdaptorTest() {
    mock_bus_ = new dbus::MockBus(dbus::Bus::Options());
    mock_dbus_proxy_ = new dbus::MockObjectProxy(
        mock_bus_.get(), DBUS_SERVICE_DBUS, dbus::ObjectPath(DBUS_PATH_DBUS));
  }

 protected:
  void ExpectCredentialsLookup(
      const std::string& expected_sender,
      std::optional<uint32_t> uid,
      std::optional<std::vector<uint8_t>> security_label_bytes) {
    EXPECT_CALL(*mock_bus_, GetObjectProxy(DBUS_SERVICE_DBUS,
                                           dbus::ObjectPath(DBUS_PATH_DBUS)))
        .WillOnce(Return(mock_dbus_proxy_.get()));
    EXPECT_CALL(*mock_dbus_proxy_, CallMethodAndBlock(_, _))
        .WillOnce(
            Invoke([expected_sender, uid, security_label_bytes](
                       dbus::MethodCall* method_call, int /*timeout_ms*/) {
              EXPECT_EQ(method_call->GetInterface(), DBUS_INTERFACE_DBUS);
              EXPECT_EQ(method_call->GetMember(), "GetConnectionCredentials");
              dbus::MessageReader reader(method_call);
              std::string queried_sender;
              EXPECT_TRUE(reader.PopString(&queried_sender));
              EXPECT_EQ(queried_sender, expected_sender);
              return base::ok(CreateCredentialsResponse(method_call, uid,
                                                        security_label_bytes));
            }));
  }

  scoped_refptr<dbus::MockBus> mock_bus_;
  scoped_refptr<dbus::MockObjectProxy> mock_dbus_proxy_;
};

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_AllowedConciergeSender) {
  const std::string kSender = ":1.100";
  constexpr uint32_t kCrosvmUid = 299;

  ExpectCredentialsLookup(kSender, kCrosvmUid,
                          ToNulTerminatedBytes("u:r:cros_vm_concierge:s0"));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_TRUE(CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  EXPECT_EQ(error.get(), nullptr);
}

TEST_F(PatchpanelAdaptorTest,
       CheckConciergeSender_AllowedConciergeWithoutTrailingNul) {
  const std::string kSender = ":1.101";
  const std::string kLabel = "u:r:cros_vm_concierge:s0";
  std::vector<uint8_t> bytes(kLabel.begin(), kLabel.end());

  ExpectCredentialsLookup(kSender, 299, bytes);

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_TRUE(CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  EXPECT_EQ(error.get(), nullptr);
}

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_AllowedTastSshRootSender) {
  const std::string kSender = ":1.200";

  ExpectCredentialsLookup(kSender, 0,
                          ToNulTerminatedBytes("u:r:cros_ssh_session:s0"));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "TerminaVmStartup");
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_TRUE(CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  EXPECT_EQ(error.get(), nullptr);
}

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_DeniedTastSshNonRootSender) {
  const std::string kSender = ":1.200";

  ExpectCredentialsLookup(kSender, 1000,
                          ToNulTerminatedBytes("u:r:cros_ssh_session:s0"));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "TerminaVmStartup");
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_DeniedCrosvmSender) {
  const std::string kSender = ":1.200";
  constexpr uint32_t kCrosvmUid = 299;

  ExpectCredentialsLookup(kSender, kCrosvmUid,
                          ToNulTerminatedBytes("u:r:cros_crosvm:s0"));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_DeniedCrosvmRootSender) {
  const std::string kSender = ":1.201";

  ExpectCredentialsLookup(kSender, 0,
                          ToNulTerminatedBytes("u:r:cros_crosvm:s0"));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_DeniedOtherRootDomain) {
  const std::string kSender = ":1.202";

  ExpectCredentialsLookup(
      kSender, 0, ToNulTerminatedBytes("u:r:cros_vhost_user_starter:s0"));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_DeniedMissingSecurityLabel) {
  const std::string kSender = ":1.203";

  ExpectCredentialsLookup(kSender, 0, std::nullopt);

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_DeniedEmptySecurityLabel) {
  const std::string kSender = ":1.204";

  ExpectCredentialsLookup(kSender, 0, std::vector<uint8_t>{'\0'});

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(PatchpanelAdaptorTest,
       CheckConciergeSender_DeniedEmbeddedNulSecurityLabel) {
  const std::string kSender = ":1.205";
  const std::string kPrefix = "u:r:cros_vm_concierge:s0";
  std::vector<uint8_t> bytes(kPrefix.begin(), kPrefix.end());
  bytes.push_back('\0');
  bytes.push_back('x');
  bytes.push_back('\0');

  ExpectCredentialsLookup(kSender, 299, bytes);

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(PatchpanelAdaptorTest,
       CheckConciergeSender_DeniedMalformedSecurityLabelType) {
  EXPECT_CALL(*mock_bus_, GetObjectProxy(DBUS_SERVICE_DBUS,
                                         dbus::ObjectPath(DBUS_PATH_DBUS)))
      .WillOnce(Return(mock_dbus_proxy_.get()));
  EXPECT_CALL(*mock_dbus_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int /*timeout_ms*/) {
        method_call->SetSerial(1);
        auto response = dbus::Response::FromMethodCall(method_call);
        dbus::MessageWriter writer(response.get());
        dbus::MessageWriter array_writer(nullptr);
        writer.OpenArray("{sv}", &array_writer);
        dbus::MessageWriter entry_writer(nullptr);
        array_writer.OpenDictEntry(&entry_writer);
        entry_writer.AppendString("LinuxSecurityLabel");
        entry_writer.AppendVariantOfString("u:r:cros_vm_concierge:s0");
        array_writer.CloseContainer(&entry_writer);
        writer.CloseContainer(&array_writer);
        return base::ok(std::move(response));
      }));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(":1.206");

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(PatchpanelAdaptorTest,
       CheckConciergeSender_DeniedMalformedUnixUserIdType) {
  EXPECT_CALL(*mock_bus_, GetObjectProxy(DBUS_SERVICE_DBUS,
                                         dbus::ObjectPath(DBUS_PATH_DBUS)))
      .WillOnce(Return(mock_dbus_proxy_.get()));
  EXPECT_CALL(*mock_dbus_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int /*timeout_ms*/) {
        method_call->SetSerial(1);
        auto response = dbus::Response::FromMethodCall(method_call);
        dbus::MessageWriter writer(response.get());
        dbus::MessageWriter array_writer(nullptr);
        writer.OpenArray("{sv}", &array_writer);
        dbus::MessageWriter entry_writer(nullptr);
        array_writer.OpenDictEntry(&entry_writer);
        entry_writer.AppendString("UnixUserID");
        entry_writer.AppendVariantOfString("0");
        array_writer.CloseContainer(&entry_writer);
        writer.CloseContainer(&array_writer);
        return base::ok(std::move(response));
      }));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(":1.207");

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_DeniedNullDbusProxy) {
  EXPECT_CALL(*mock_bus_, GetObjectProxy(DBUS_SERVICE_DBUS,
                                         dbus::ObjectPath(DBUS_PATH_DBUS)))
      .WillOnce(Return(nullptr));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(":1.208");

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_BusError) {
  EXPECT_CALL(*mock_bus_, GetObjectProxy(DBUS_SERVICE_DBUS,
                                         dbus::ObjectPath(DBUS_PATH_DBUS)))
      .WillOnce(Return(mock_dbus_proxy_.get()));
  EXPECT_CALL(*mock_dbus_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Return(base::unexpected(
          dbus::Error(DBUS_ERROR_FAILED, "GetConnectionCredentials failed"))));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(":1.200");

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_EmptySenderDenied) {
  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_INVALID_ARGS);
}

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_MissingMessageDenied) {
  brillo::ErrorPtr error;
  EXPECT_FALSE(CheckConciergeSender(nullptr, mock_bus_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_INVALID_ARGS);
}

TEST_F(PatchpanelAdaptorTest, CheckConciergeSender_MissingBusDenied) {
  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>("org.chromium.PatchPanel",
                                         "ArcVmStartup");
  method_call->SetSender(":1.100");

  brillo::ErrorPtr error;
  EXPECT_FALSE(CheckConciergeSender(method_call.get(), nullptr, &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_FAILED);
}

}  // namespace patchpanel
