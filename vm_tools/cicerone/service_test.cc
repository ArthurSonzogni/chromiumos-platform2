// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "vm_tools/cicerone/service.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <base/memory/scoped_refptr.h>
#include <base/types/expected.h>
#include <brillo/errors/error.h>
#include <chromeos/dbus/service_constants.h>
#include <dbus/dbus-protocol.h>
#include <dbus/error.h>
#include <dbus/message.h>
#include <dbus/mock_bus.h>
#include <dbus/mock_object_proxy.h>
#include <dbus/object_path.h>
#include <gmock/gmock.h>
#include <google/protobuf/repeated_field.h>
#include <gtest/gtest.h>
#include <vm_cicerone/cicerone_service.pb.h>
#include <vm_protos/proto_bindings/common.pb.h>
#include <vm_protos/proto_bindings/container_guest.grpc.pb.h>

#include "vm_tools/cicerone/service_testing_helper.h"
#include "vm_tools/cicerone/virtual_machine.h"

using testing::_;
using testing::Invoke;
using testing::Return;

namespace vm_tools::cicerone {
namespace {

TEST(ServiceTest, FilterContainerFeaturesBaguetteStripsImeFeatures) {
  google::protobuf::RepeatedField<int> features;
  features.Add(vm_tools::cicerone::ContainerFeature::UNKNOWN);
  features.Add(vm_tools::cicerone::ContainerFeature::ENABLE_GTK3_IME_SUPPORT);
  features.Add(vm_tools::cicerone::ContainerFeature::ENABLE_QT_IME_SUPPORT);
  features.Add(
      vm_tools::cicerone::ContainerFeature::ENABLE_VIRTUAL_KEYBOARD_SUPPORT);

  EXPECT_EQ(FilterContainerFeatures(VirtualMachine::VmType::BAGUETTE, features),
            std::vector<vm_tools::container::ContainerFeature>(
                {vm_tools::container::ContainerFeature::UNKNOWN}));
}

TEST(ServiceTest, FilterContainerFeaturesBaguetteAllImeFeaturesFiltered) {
  google::protobuf::RepeatedField<int> features;
  features.Add(vm_tools::cicerone::ContainerFeature::ENABLE_GTK3_IME_SUPPORT);
  features.Add(vm_tools::cicerone::ContainerFeature::ENABLE_QT_IME_SUPPORT);
  features.Add(
      vm_tools::cicerone::ContainerFeature::ENABLE_VIRTUAL_KEYBOARD_SUPPORT);

  EXPECT_TRUE(
      FilterContainerFeatures(VirtualMachine::VmType::BAGUETTE, features)
          .empty());
}

TEST(ServiceTest, FilterContainerFeaturesNonBaguetteForwardsAllFeatures) {
  google::protobuf::RepeatedField<int> features;
  features.Add(vm_tools::cicerone::ContainerFeature::UNKNOWN);
  features.Add(vm_tools::cicerone::ContainerFeature::ENABLE_GTK3_IME_SUPPORT);
  features.Add(vm_tools::cicerone::ContainerFeature::ENABLE_QT_IME_SUPPORT);
  features.Add(
      vm_tools::cicerone::ContainerFeature::ENABLE_VIRTUAL_KEYBOARD_SUPPORT);

  const std::vector<vm_tools::container::ContainerFeature> expected = {
      vm_tools::container::ContainerFeature::UNKNOWN,
      vm_tools::container::ContainerFeature::ENABLE_GTK3_IME_SUPPORT,
      vm_tools::container::ContainerFeature::ENABLE_QT_IME_SUPPORT,
      vm_tools::container::ContainerFeature::ENABLE_VIRTUAL_KEYBOARD_SUPPORT,
  };

  EXPECT_EQ(FilterContainerFeatures(VirtualMachine::VmType::TERMINA, features),
            expected);
  EXPECT_EQ(
      FilterContainerFeatures(VirtualMachine::VmType::BRUSCHETTA, features),
      expected);
}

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

class CiceroneSenderCheckTest : public testing::Test {
 public:
  CiceroneSenderCheckTest() {
    mock_bus_ = new dbus::MockBus(dbus::Bus::Options());
    mock_dbus_proxy_ = new dbus::MockObjectProxy(
        mock_bus_.get(), DBUS_SERVICE_DBUS, dbus::ObjectPath(DBUS_PATH_DBUS));
  }

 protected:
  void ExpectCredentialsLookup(
      const std::string& expected_sender,
      std::optional<uint32_t> uid,
      std::optional<std::vector<uint8_t>> security_label_bytes) {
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

TEST_F(CiceroneSenderCheckTest, AllowedConciergeSender) {
  const std::string kSender = ":1.100";
  constexpr uint32_t kCrosvmUid = 299;

  ExpectCredentialsLookup(kSender, kCrosvmUid,
                          ToNulTerminatedBytes("u:r:cros_vm_concierge:s0"));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>(kVmCiceroneInterface,
                                         kNotifyVmStartedMethod);
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_TRUE(
      CheckConciergeSender(method_call.get(), mock_dbus_proxy_.get(), &error));
  EXPECT_EQ(error.get(), nullptr);
}

TEST_F(CiceroneSenderCheckTest, AllowedConciergeWithoutTrailingNul) {
  const std::string kSender = ":1.101";
  const std::string kLabel = "u:r:cros_vm_concierge:s0";
  std::vector<uint8_t> bytes(kLabel.begin(), kLabel.end());

  ExpectCredentialsLookup(kSender, 299, bytes);

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>(kVmCiceroneInterface,
                                         kNotifyVmStartedMethod);
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_TRUE(
      CheckConciergeSender(method_call.get(), mock_dbus_proxy_.get(), &error));
  EXPECT_EQ(error.get(), nullptr);
}

TEST_F(CiceroneSenderCheckTest, DeniedCrosvmSender) {
  const std::string kSender = ":1.200";
  constexpr uint32_t kCrosvmUid = 299;

  ExpectCredentialsLookup(kSender, kCrosvmUid,
                          ToNulTerminatedBytes("u:r:cros_crosvm:s0"));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>(kVmCiceroneInterface,
                                         kGetContainerTokenMethod);
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_dbus_proxy_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(CiceroneSenderCheckTest, DeniedCrosvmRootSender) {
  const std::string kSender = ":1.201";

  ExpectCredentialsLookup(kSender, 0,
                          ToNulTerminatedBytes("u:r:cros_crosvm:s0"));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>(kVmCiceroneInterface,
                                         kNotifyVmStoppedMethod);
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_dbus_proxy_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(CiceroneSenderCheckTest, DeniedNonConciergeRootSender) {
  const std::string kSender = ":1.202";

  ExpectCredentialsLookup(kSender, 0, ToNulTerminatedBytes("u:r:chromeos:s0"));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>(kVmCiceroneInterface,
                                         kNotifyVmStoppingMethod);
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_dbus_proxy_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(CiceroneSenderCheckTest, DeniedMissingSecurityLabel) {
  const std::string kSender = ":1.203";

  ExpectCredentialsLookup(kSender, 299, std::nullopt);

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>(kVmCiceroneInterface,
                                         kNotifyVmStartedMethod);
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_dbus_proxy_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(CiceroneSenderCheckTest, DeniedEmptySecurityLabel) {
  const std::string kSender = ":1.204";

  ExpectCredentialsLookup(kSender, 299, std::vector<uint8_t>{'\0'});

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>(kVmCiceroneInterface,
                                         kNotifyVmStartedMethod);
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_dbus_proxy_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(CiceroneSenderCheckTest, DeniedEmbeddedNulSecurityLabel) {
  const std::string kSender = ":1.205";
  const std::string kPrefix = "u:r:cros_vm_concierge:s0";
  std::vector<uint8_t> bytes(kPrefix.begin(), kPrefix.end());
  bytes.push_back('\0');
  bytes.push_back('x');
  bytes.push_back('\0');

  ExpectCredentialsLookup(kSender, 299, bytes);

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>(kVmCiceroneInterface,
                                         kNotifyVmStartedMethod);
  method_call->SetSender(kSender);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_dbus_proxy_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(CiceroneSenderCheckTest, DeniedMalformedSecurityLabelType) {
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
      std::make_unique<dbus::MethodCall>(kVmCiceroneInterface,
                                         kNotifyVmStartedMethod);
  method_call->SetSender(":1.206");

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_dbus_proxy_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(CiceroneSenderCheckTest, DeniedBusError) {
  EXPECT_CALL(*mock_dbus_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Return(base::unexpected(
          dbus::Error(DBUS_ERROR_FAILED, "GetConnectionCredentials failed"))));

  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>(kVmCiceroneInterface,
                                         kNotifyVmStartedMethod);
  method_call->SetSender(":1.200");

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_dbus_proxy_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_ACCESS_DENIED);
}

TEST_F(CiceroneSenderCheckTest, DeniedEmptySender) {
  std::unique_ptr<dbus::MethodCall> method_call =
      std::make_unique<dbus::MethodCall>(kVmCiceroneInterface,
                                         kNotifyVmStartedMethod);

  brillo::ErrorPtr error;
  EXPECT_FALSE(
      CheckConciergeSender(method_call.get(), mock_dbus_proxy_.get(), &error));
  ASSERT_NE(error.get(), nullptr);
  EXPECT_EQ(error->GetCode(), DBUS_ERROR_INVALID_ARGS);
}

TEST(CiceroneServiceTest, UnauthorizedCrosvmRejectedOnAllConciergeMethods) {
  ServiceTestingHelper test_framework(ServiceTestingHelper::NORMAL_MOCKS);
  test_framework.SetUpDefaultVmAndContainer();

  // Simulate a compromised crosvm process attempting to call all four
  // concierge-only D-Bus methods.
  EXPECT_CALL(test_framework.get_mock_dbus_proxy(), CallMethodAndBlock(_, _))
      .Times(4)
      .WillRepeatedly(
          Invoke([](dbus::MethodCall* method_call, int /*timeout_ms*/) {
            return base::ok(CreateCredentialsResponse(
                method_call, 299, ToNulTerminatedBytes("u:r:cros_crosvm:s0")));
          }));

  std::string error_name;

  NotifyVmStartedRequest start_request;
  start_request.set_owner_id(ServiceTestingHelper::kDefaultOwnerId);
  start_request.set_vm_name("rogue_vm");
  start_request.set_cid(999);
  test_framework.CallDBusExpectError(ServiceTestingHelper::kNotifyVmStarted,
                                     start_request, &error_name);
  EXPECT_EQ(error_name, DBUS_ERROR_ACCESS_DENIED);

  NotifyVmStoppingRequest stopping_request;
  stopping_request.set_owner_id(ServiceTestingHelper::kDefaultOwnerId);
  stopping_request.set_vm_name(ServiceTestingHelper::kDefaultVmName);
  test_framework.CallDBusExpectError(ServiceTestingHelper::kNotifyVmStopping,
                                     stopping_request, &error_name);
  EXPECT_EQ(error_name, DBUS_ERROR_ACCESS_DENIED);

  NotifyVmStoppedRequest stopped_request;
  stopped_request.set_owner_id(ServiceTestingHelper::kDefaultOwnerId);
  stopped_request.set_vm_name(ServiceTestingHelper::kDefaultVmName);
  test_framework.CallDBusExpectError(ServiceTestingHelper::kNotifyVmStopped,
                                     stopped_request, &error_name);
  EXPECT_EQ(error_name, DBUS_ERROR_ACCESS_DENIED);

  ContainerTokenRequest token_request;
  token_request.set_owner_id(ServiceTestingHelper::kDefaultOwnerId);
  token_request.set_vm_name(ServiceTestingHelper::kDefaultVmName);
  token_request.set_container_name("attacker_container");
  test_framework.CallDBusExpectError(ServiceTestingHelper::kGetContainerToken,
                                     token_request, &error_name);
  EXPECT_EQ(error_name, DBUS_ERROR_ACCESS_DENIED);

  // Clear the explicit unauthorized expectation so subsequent calls fall back
  // to ServiceTestingHelper's default vm_concierge ON_CALL.
  test_framework.VerifyAndClearMockExpectations();

  // Verify the unauthorized NotifyVmStarted did not register rogue_vm and the
  // unauthorized NotifyVmStopped did not tear down the default VM.
  ContainerTokenRequest rogue_token_request;
  rogue_token_request.set_owner_id(ServiceTestingHelper::kDefaultOwnerId);
  rogue_token_request.set_vm_name("rogue_vm");
  rogue_token_request.set_container_name("c");
  ContainerTokenResponse token_response;
  test_framework.CallDBus(ServiceTestingHelper::kGetContainerToken,
                          rogue_token_request, &token_response);
  EXPECT_TRUE(token_response.container_token().empty());

  test_framework.CallDBus(ServiceTestingHelper::kGetContainerToken,
                          token_request, &token_response);
  EXPECT_FALSE(token_response.container_token().empty());
}

}  // namespace vm_tools::cicerone
