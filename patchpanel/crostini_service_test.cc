// Copyright 2023 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "patchpanel/crostini_service.h"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <base/types/expected.h>
#include <chromeos/dbus/service_constants.h>
#include <chromeos/net-base/ipv4_address.h>
#include <chromeos/net-base/ipv6_address.h>
#include <chromeos/net-base/network_config.h>
#include <dbus/dbus-protocol.h>
#include <dbus/error.h>
#include <dbus/message.h>
#include <dbus/mock_bus.h>
#include <dbus/mock_object_proxy.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <metrics/metrics_library_mock.h>
#include <patchpanel/proto_bindings/patchpanel_service.pb.h>

#include "patchpanel/address_manager.h"
#include "patchpanel/datapath.h"
#include "patchpanel/dbus_client_notifier.h"
#include "patchpanel/fake_process_runner.h"
#include "patchpanel/mock_datapath.h"
#include "patchpanel/mock_forwarding_service.h"
#include "patchpanel/mock_system.h"
#include "patchpanel/routing_service.h"

using testing::_;
using testing::AnyNumber;
using testing::Eq;
using testing::Invoke;
using testing::Mock;
using testing::NiceMock;
using testing::Pair;
using testing::Pointee;
using testing::Return;
using testing::ReturnRef;
using testing::StrEq;
using testing::UnorderedElementsAre;

namespace patchpanel {
namespace {

MATCHER_P(ShillDeviceHasInterfaceName, expected_ifname, "") {
  return arg.ifname == expected_ifname;
}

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

class CrostiniServiceTest : public testing::Test,
                            public patchpanel::DbusClientNotifier {
 protected:
  void SetUp() override {
    ON_CALL(*mock_bus_, GetObjectProxy)
        .WillByDefault(Return(mock_proxy_.get()));
    ON_CALL(system_, IsDevModeEnabled).WillByDefault(Return(false));
    datapath_ =
        std::make_unique<NiceMock<MockDatapath>>(&process_runner_, &system_);
    addr_mgr_ = std::make_unique<AddressManager>();
    forwarding_service_ = std::make_unique<NiceMock<MockForwardingService>>();
    network_device_signals_.clear();
  }

  std::unique_ptr<CrostiniService> NewService() {
    return std::make_unique<CrostiniService>(
        mock_bus_, addr_mgr_.get(), datapath_.get(), forwarding_service_.get(),
        this, &system_);
  }

  // DbusClientNotifier overrides
  void OnNetworkDeviceChanged(
      std::unique_ptr<NetworkDevice> virtual_device,
      NetworkDeviceChangedSignal::Event event) override {
    guest_device_events_[virtual_device->ifname()] = event;
    network_device_signals_[virtual_device->ifname()].CopyFrom(*virtual_device);
  }
  void OnNetworkConfigurationChanged() override {}
  void OnNeighborReachabilityEvent(
      int ifindex,
      const net_base::IPAddress& ip_addr,
      NeighborLinkMonitor::NeighborRole role,
      NeighborReachabilityEventSignal::EventType event_type) override {}

  scoped_refptr<NiceMock<dbus::MockBus>> mock_bus_{
      new NiceMock<dbus::MockBus>{dbus::Bus::Options{}}};
  scoped_refptr<NiceMock<dbus::MockObjectProxy>> mock_proxy_{
      new NiceMock<dbus::MockObjectProxy>(
          mock_bus_.get(), "interface", dbus::ObjectPath("/path"))};

  FakeProcessRunner process_runner_;
  NiceMock<MockSystem> system_;
  std::unique_ptr<AddressManager> addr_mgr_;
  std::unique_ptr<MockDatapath> datapath_;
  std::unique_ptr<MockForwardingService> forwarding_service_;

  std::map<std::string, NetworkDeviceChangedSignal::Event> guest_device_events_;
  std::map<std::string, NetworkDevice> network_device_signals_;
};

TEST_F(CrostiniServiceTest, StartStopCrostiniVM) {
  constexpr uint64_t vm_id = 101;
  auto crostini = NewService();

  ShillClient::Device wlan0_dev;
  wlan0_dev.ifname = "wlan0";
  crostini->OnShillDefaultLogicalDeviceChanged(&wlan0_dev, nullptr);

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap0"));
  EXPECT_CALL(*datapath_, AddIPv4Route).WillOnce(Return(true));
  EXPECT_CALL(*datapath_,
              StartRoutingDeviceAsUser("vmtap0", TrafficSource::kCrostiniVM, _,
                                       Eq(std::nullopt), Eq(std::nullopt),
                                       Eq(std::nullopt)));
  EXPECT_CALL(*datapath_, AddInboundIPv4DNAT).Times(0);
  EXPECT_CALL(*forwarding_service_,
              StartGuestIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"),
                                          "vmtap0", Eq(std::nullopt),
                                          Eq(std::nullopt)));
  EXPECT_CALL(
      *forwarding_service_,
      StartMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0",
                               MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StartBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0"));

  // There should be no virtual device before the VM starts.
  ASSERT_EQ(nullptr, crostini->GetDevice(vm_id));
  EXPECT_TRUE(crostini->GetDevices().empty());

  // The virtual datapath for the Crostini VM can successfully start.
  auto* device = crostini->Start(vm_id, CrostiniService::VMType::kTermina);
  Mock::VerifyAndClearExpectations(datapath_.get());
  Mock::VerifyAndClearExpectations(forwarding_service_.get());

  ASSERT_NE(nullptr, device);
  EXPECT_NE(std::nullopt, device->lxd_ipv4_subnet());
  EXPECT_NE(std::nullopt, device->lxd_ipv4_address());
  EXPECT_EQ("vmtap0", device->tap_device_ifname());
  auto it = guest_device_events_.find("vmtap0");
  ASSERT_NE(guest_device_events_.end(), it);
  EXPECT_EQ(NetworkDeviceChangedSignal::DEVICE_ADDED, it->second);
  guest_device_events_.clear();

  // After starting, there should be a virtual device.
  EXPECT_EQ(device, crostini->GetDevice(vm_id));
  auto devices = crostini->GetDevices();
  ASSERT_FALSE(devices.empty());
  EXPECT_EQ(device, devices[0]);

  // The virtual datapath for the Crostini VM can successfully stop.
  EXPECT_CALL(*datapath_, RemoveInterface("vmtap0"));
  EXPECT_CALL(*datapath_,
              StopRoutingDevice("vmtap0", TrafficSource::kCrostiniVM));
  EXPECT_CALL(*datapath_, RemoveInboundIPv4DNAT).Times(0);
  EXPECT_CALL(
      *forwarding_service_,
      StopIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0"));
  EXPECT_CALL(
      *forwarding_service_,
      StopMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0",
                              MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StopBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0"));
  crostini->Stop(vm_id);
  it = guest_device_events_.find("vmtap0");
  ASSERT_NE(guest_device_events_.end(), it);
  EXPECT_EQ(NetworkDeviceChangedSignal::DEVICE_REMOVED, it->second);

  // After stopping the datapath setup, there should be no virtual device.
  EXPECT_EQ(nullptr, crostini->GetDevice(vm_id));
  EXPECT_TRUE(crostini->GetDevices().empty());
}

TEST_F(CrostiniServiceTest, StartStopBruschettaVM) {
  constexpr uint64_t vm_id = 101;
  auto crostini = NewService();

  ShillClient::Device wlan0_dev;
  wlan0_dev.ifname = "wlan0";
  crostini->OnShillDefaultLogicalDeviceChanged(&wlan0_dev, nullptr);

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap0"));
  EXPECT_CALL(*datapath_, AddIPv4Route).Times(0);
  EXPECT_CALL(*datapath_,
              StartRoutingDeviceAsUser("vmtap0", TrafficSource::kBruschettaVM,
                                       _, Eq(std::nullopt), Eq(std::nullopt),
                                       Eq(std::nullopt)));
  EXPECT_CALL(*datapath_, AddInboundIPv4DNAT).Times(0);
  EXPECT_CALL(*forwarding_service_,
              StartGuestIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"),
                                          "vmtap0", Eq(std::nullopt),
                                          Eq(std::nullopt)));
  EXPECT_CALL(
      *forwarding_service_,
      StartMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0",
                               MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StartBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0"));

  // There should be no virtual device before the VM starts.
  ASSERT_EQ(nullptr, crostini->GetDevice(vm_id));
  EXPECT_TRUE(crostini->GetDevices().empty());

  // The virtual datapath for the Bruschetta VM can successfully start.
  auto* device = crostini->Start(vm_id, CrostiniService::VMType::kBruschetta);
  Mock::VerifyAndClearExpectations(datapath_.get());
  Mock::VerifyAndClearExpectations(forwarding_service_.get());

  ASSERT_NE(nullptr, device);
  EXPECT_EQ(std::nullopt, device->lxd_ipv4_subnet());
  EXPECT_EQ(std::nullopt, device->lxd_ipv4_address());
  EXPECT_EQ("vmtap0", device->tap_device_ifname());
  auto it = guest_device_events_.find("vmtap0");
  ASSERT_NE(guest_device_events_.end(), it);
  EXPECT_EQ(NetworkDeviceChangedSignal::DEVICE_ADDED, it->second);
  guest_device_events_.clear();

  // After starting, there should be a virtual device.
  EXPECT_EQ(device, crostini->GetDevice(vm_id));
  auto devices = crostini->GetDevices();
  ASSERT_FALSE(devices.empty());
  EXPECT_EQ(device, devices[0]);

  // The virtual datapath for the Bruschetta VM can successfully stop.
  EXPECT_CALL(*datapath_, RemoveInterface("vmtap0"));
  EXPECT_CALL(*datapath_,
              StopRoutingDevice("vmtap0", TrafficSource::kBruschettaVM));
  EXPECT_CALL(*datapath_, RemoveInboundIPv4DNAT).Times(0);
  EXPECT_CALL(
      *forwarding_service_,
      StopIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0"));
  EXPECT_CALL(
      *forwarding_service_,
      StopMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0",
                              MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StopBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0"));
  crostini->Stop(vm_id);
  it = guest_device_events_.find("vmtap0");
  ASSERT_NE(guest_device_events_.end(), it);
  EXPECT_EQ(NetworkDeviceChangedSignal::DEVICE_REMOVED, it->second);

  // After stopping the datapath setup, there should be no virtual device.
  EXPECT_EQ(nullptr, crostini->GetDevice(vm_id));
  EXPECT_TRUE(crostini->GetDevices().empty());
}

TEST_F(CrostiniServiceTest, MultipleVMs) {
  constexpr uint64_t vm_id1 = 101;
  constexpr uint64_t vm_id2 = 102;
  constexpr uint64_t vm_id3 = 103;
  auto crostini = NewService();

  ShillClient::Device wlan0_dev;
  wlan0_dev.ifname = "wlan0";
  crostini->OnShillDefaultLogicalDeviceChanged(&wlan0_dev, nullptr);

  // There should be no virtual device before any VM starts.
  ASSERT_EQ(nullptr, crostini->GetDevice(vm_id1));
  ASSERT_EQ(nullptr, crostini->GetDevice(vm_id2));
  ASSERT_EQ(nullptr, crostini->GetDevice(vm_id3));
  EXPECT_TRUE(crostini->GetDevices().empty());

  // Start first Crostini VM.
  EXPECT_CALL(*datapath_, AddIPv4Route).WillRepeatedly(Return(true));
  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))

      .WillOnce(Return("vmtap0"));
  EXPECT_CALL(*datapath_,
              StartRoutingDeviceAsUser("vmtap0", TrafficSource::kCrostiniVM, _,
                                       Eq(std::nullopt), Eq(std::nullopt),
                                       Eq(std::nullopt)));
  EXPECT_CALL(*datapath_, AddInboundIPv4DNAT).Times(0);
  EXPECT_CALL(*forwarding_service_,
              StartGuestIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"),
                                          "vmtap0", Eq(std::nullopt),
                                          Eq(std::nullopt)));
  EXPECT_CALL(
      *forwarding_service_,
      StartMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0",
                               MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StartBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0"));
  auto* device = crostini->Start(vm_id1, CrostiniService::VMType::kTermina);
  ASSERT_NE(nullptr, device);
  ASSERT_EQ("vmtap0", device->tap_device_ifname());
  auto it = guest_device_events_.find("vmtap0");
  ASSERT_NE(guest_device_events_.end(), it);
  ASSERT_EQ(NetworkDeviceChangedSignal::DEVICE_ADDED, it->second);
  guest_device_events_.clear();
  Mock::VerifyAndClearExpectations(datapath_.get());
  Mock::VerifyAndClearExpectations(forwarding_service_.get());

  // After starting, there should be a virtual device for that VM.
  ASSERT_EQ(device, crostini->GetDevice(vm_id1));

  // Start Bruschetta VM.
  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap1"));
  EXPECT_CALL(*datapath_, AddIPv4Route).Times(0);
  EXPECT_CALL(*datapath_,
              StartRoutingDeviceAsUser("vmtap1", TrafficSource::kBruschettaVM,
                                       _, Eq(std::nullopt), Eq(std::nullopt),
                                       Eq(std::nullopt)));
  EXPECT_CALL(*datapath_, AddInboundIPv4DNAT).Times(0);
  EXPECT_CALL(*forwarding_service_,
              StartGuestIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"),
                                          "vmtap1", Eq(std::nullopt),
                                          Eq(std::nullopt)));
  EXPECT_CALL(
      *forwarding_service_,
      StartMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap1",
                               MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StartBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap1"));
  device = crostini->Start(vm_id2, CrostiniService::VMType::kBruschetta);
  ASSERT_NE(nullptr, device);
  ASSERT_EQ("vmtap1", device->tap_device_ifname());
  it = guest_device_events_.find("vmtap1");
  ASSERT_NE(guest_device_events_.end(), it);
  ASSERT_EQ(NetworkDeviceChangedSignal::DEVICE_ADDED, it->second);
  guest_device_events_.clear();
  Mock::VerifyAndClearExpectations(datapath_.get());
  Mock::VerifyAndClearExpectations(forwarding_service_.get());

  // After starting that second VM, there should be another virtual device.
  ASSERT_EQ(device, crostini->GetDevice(vm_id2));

  // Start second Crostini VM.
  EXPECT_CALL(*datapath_, AddIPv4Route).WillRepeatedly(Return(true));
  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap2"));
  EXPECT_CALL(*datapath_,
              StartRoutingDeviceAsUser("vmtap2", TrafficSource::kCrostiniVM, _,
                                       Eq(std::nullopt), Eq(std::nullopt),
                                       Eq(std::nullopt)));
  EXPECT_CALL(*forwarding_service_,
              StartGuestIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"),
                                          "vmtap2", Eq(std::nullopt),
                                          Eq(std::nullopt)));
  EXPECT_CALL(
      *forwarding_service_,
      StartMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap2",
                               MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StartBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap2"));
  EXPECT_CALL(*datapath_, AddInboundIPv4DNAT).Times(0);
  device = crostini->Start(vm_id3, CrostiniService::VMType::kTermina);
  ASSERT_NE(nullptr, device);
  ASSERT_EQ("vmtap2", device->tap_device_ifname());
  it = guest_device_events_.find("vmtap2");
  ASSERT_NE(guest_device_events_.end(), it);
  ASSERT_EQ(NetworkDeviceChangedSignal::DEVICE_ADDED, it->second);
  guest_device_events_.clear();
  Mock::VerifyAndClearExpectations(datapath_.get());
  Mock::VerifyAndClearExpectations(forwarding_service_.get());

  // After starting that third VM, there should be another virtual device.
  ASSERT_EQ(device, crostini->GetDevice(vm_id3));

  // There are three virtual devices owned by CrostiniService.
  auto devices = crostini->GetDevices();
  ASSERT_FALSE(devices.empty());
  for (const auto* dev : devices) {
    if (dev->tap_device_ifname() == "vmtap0") {
      ASSERT_EQ(CrostiniService::VMType::kTermina, dev->type());
    } else if (dev->tap_device_ifname() == "vmtap1") {
      ASSERT_EQ(CrostiniService::VMType::kBruschetta, dev->type());
    } else if (dev->tap_device_ifname() == "vmtap2") {
      ASSERT_EQ(CrostiniService::VMType::kTermina, dev->type());
    } else {
      FAIL() << "Unexpected guest Device " << dev->tap_device_ifname();
    }
  }

  // Stop first Crostini VM. Its virtual device is destroyed.
  EXPECT_CALL(*datapath_, RemoveInterface("vmtap0"));
  EXPECT_CALL(*datapath_,
              StopRoutingDevice("vmtap0", TrafficSource::kCrostiniVM));
  EXPECT_CALL(*datapath_, RemoveInboundIPv4DNAT).Times(0);
  EXPECT_CALL(
      *forwarding_service_,
      StopIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0"));
  EXPECT_CALL(
      *forwarding_service_,
      StopMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0",
                              MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StopBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0"));
  crostini->Stop(vm_id1);
  ASSERT_EQ(nullptr, crostini->GetDevice(vm_id1));
  it = guest_device_events_.find("vmtap0");
  ASSERT_NE(guest_device_events_.end(), it);
  ASSERT_EQ(NetworkDeviceChangedSignal::DEVICE_REMOVED, it->second);
  guest_device_events_.clear();
  Mock::VerifyAndClearExpectations(datapath_.get());
  Mock::VerifyAndClearExpectations(forwarding_service_.get());

  // Stop second Crostini VM. Its virtual device is destroyed.
  EXPECT_CALL(*datapath_, RemoveInterface("vmtap2"));
  EXPECT_CALL(*datapath_,
              StopRoutingDevice("vmtap2", TrafficSource::kCrostiniVM));
  EXPECT_CALL(*datapath_, RemoveInboundIPv4DNAT).Times(0);
  EXPECT_CALL(
      *forwarding_service_,
      StopIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap2"));
  EXPECT_CALL(
      *forwarding_service_,
      StopMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap2",
                              MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StopBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap2"));
  crostini->Stop(vm_id3);
  ASSERT_EQ(nullptr, crostini->GetDevice(vm_id3));
  it = guest_device_events_.find("vmtap2");
  ASSERT_NE(guest_device_events_.end(), it);
  ASSERT_EQ(NetworkDeviceChangedSignal::DEVICE_REMOVED, it->second);
  guest_device_events_.clear();
  Mock::VerifyAndClearExpectations(datapath_.get());

  // Stop Bruschetta VM. Its virtual device is destroyed.
  EXPECT_CALL(*datapath_, RemoveInterface("vmtap1"));
  EXPECT_CALL(*datapath_,
              StopRoutingDevice("vmtap1", TrafficSource::kBruschettaVM));
  EXPECT_CALL(*datapath_, RemoveInboundIPv4DNAT).Times(0);
  EXPECT_CALL(
      *forwarding_service_,
      StopIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap1"));
  EXPECT_CALL(
      *forwarding_service_,
      StopMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap1",
                              MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StopBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap1"));
  crostini->Stop(vm_id2);
  ASSERT_EQ(nullptr, crostini->GetDevice(vm_id2));
  it = guest_device_events_.find("vmtap1");
  ASSERT_NE(guest_device_events_.end(), it);
  ASSERT_EQ(NetworkDeviceChangedSignal::DEVICE_REMOVED, it->second);

  // There are no more virtual devices left.
  ASSERT_TRUE(crostini->GetDevices().empty());
}

TEST_F(CrostiniServiceTest, DefaultLogicalDeviceChange) {
  constexpr uint64_t vm_id1 = 101;
  constexpr uint64_t vm_id2 = 102;
  auto crostini = NewService();

  // Start a Crostini VM and a Bruschetta VM.
  EXPECT_CALL(*datapath_, AddIPv4Route).WillRepeatedly(Return(true));
  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap0"))
      .WillOnce(Return("vmtap1"));
  EXPECT_CALL(*datapath_,
              StartRoutingDeviceAsUser("vmtap0", TrafficSource::kCrostiniVM, _,
                                       Eq(std::nullopt), Eq(std::nullopt),
                                       Eq(std::nullopt)));
  EXPECT_CALL(*datapath_,
              StartRoutingDeviceAsUser("vmtap1", TrafficSource::kBruschettaVM,
                                       _, Eq(std::nullopt), Eq(std::nullopt),
                                       Eq(std::nullopt)));
  EXPECT_CALL(*datapath_, AddInboundIPv4DNAT).Times(0);
  EXPECT_CALL(*forwarding_service_, StartGuestIPv6NDPForwarding).Times(0);
  EXPECT_CALL(*forwarding_service_, StartMulticastForwarding).Times(0);
  EXPECT_CALL(*forwarding_service_, StartBroadcastForwarding).Times(0);

  crostini->Start(vm_id1, CrostiniService::VMType::kTermina);
  crostini->Start(vm_id2, CrostiniService::VMType::kBruschetta);
  Mock::VerifyAndClearExpectations(datapath_.get());
  Mock::VerifyAndClearExpectations(forwarding_service_.get());

  // A logical default Device is available.
  ShillClient::Device wlan0_dev;
  wlan0_dev.ifname = "wlan0";
  EXPECT_CALL(*datapath_, AddInboundIPv4DNAT).Times(0);
  EXPECT_CALL(*forwarding_service_,
              StartGuestIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"),
                                          "vmtap0", Eq(std::nullopt),
                                          Eq(std::nullopt)));
  EXPECT_CALL(
      *forwarding_service_,
      StartMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0",
                               MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StartBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0"));
  EXPECT_CALL(*forwarding_service_,
              StartGuestIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"),
                                          "vmtap1", Eq(std::nullopt),
                                          Eq(std::nullopt)));
  EXPECT_CALL(
      *forwarding_service_,
      StartMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap1",
                               MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StartBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap1"));
  crostini->OnShillDefaultLogicalDeviceChanged(&wlan0_dev, nullptr);
  Mock::VerifyAndClearExpectations(datapath_.get());
  Mock::VerifyAndClearExpectations(forwarding_service_.get());

  // The logical default Device changes.
  ShillClient::Device eth0_dev;
  eth0_dev.ifname = "eth0";
  EXPECT_CALL(*datapath_, RemoveInboundIPv4DNAT).Times(0);
  EXPECT_CALL(*datapath_, AddInboundIPv4DNAT).Times(0);
  EXPECT_CALL(
      *forwarding_service_,
      StopIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0"));
  EXPECT_CALL(
      *forwarding_service_,
      StopMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0",
                              MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StopBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap0"));
  EXPECT_CALL(
      *forwarding_service_,
      StopIPv6NDPForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap1"));
  EXPECT_CALL(
      *forwarding_service_,
      StopMulticastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap1",
                              MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StopBroadcastForwarding(ShillDeviceHasInterfaceName("wlan0"), "vmtap1"));

  EXPECT_CALL(
      *forwarding_service_,
      StartGuestIPv6NDPForwarding(ShillDeviceHasInterfaceName("eth0"), "vmtap0",
                                  Eq(std::nullopt), Eq(std::nullopt)));
  EXPECT_CALL(
      *forwarding_service_,
      StartMulticastForwarding(ShillDeviceHasInterfaceName("eth0"), "vmtap0",
                               MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StartBroadcastForwarding(ShillDeviceHasInterfaceName("eth0"), "vmtap0"));
  EXPECT_CALL(
      *forwarding_service_,
      StartGuestIPv6NDPForwarding(ShillDeviceHasInterfaceName("eth0"), "vmtap1",
                                  Eq(std::nullopt), Eq(std::nullopt)));
  EXPECT_CALL(
      *forwarding_service_,
      StartMulticastForwarding(ShillDeviceHasInterfaceName("eth0"), "vmtap1",
                               MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StartBroadcastForwarding(ShillDeviceHasInterfaceName("eth0"), "vmtap1"));
  crostini->OnShillDefaultLogicalDeviceChanged(&eth0_dev, &wlan0_dev);
  Mock::VerifyAndClearExpectations(datapath_.get());
  Mock::VerifyAndClearExpectations(forwarding_service_.get());

  // The logical default Device is not available anymore.
  EXPECT_CALL(*datapath_, RemoveInboundIPv4DNAT).Times(0);
  EXPECT_CALL(
      *forwarding_service_,
      StopIPv6NDPForwarding(ShillDeviceHasInterfaceName("eth0"), "vmtap0"));
  EXPECT_CALL(
      *forwarding_service_,
      StopMulticastForwarding(ShillDeviceHasInterfaceName("eth0"), "vmtap0",
                              MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StopBroadcastForwarding(ShillDeviceHasInterfaceName("eth0"), "vmtap0"));
  EXPECT_CALL(
      *forwarding_service_,
      StopIPv6NDPForwarding(ShillDeviceHasInterfaceName("eth0"), "vmtap1"));
  EXPECT_CALL(
      *forwarding_service_,
      StopMulticastForwarding(ShillDeviceHasInterfaceName("eth0"), "vmtap1",
                              MulticastForwarder::Direction::kTwoWays));
  EXPECT_CALL(
      *forwarding_service_,
      StopBroadcastForwarding(ShillDeviceHasInterfaceName("eth0"), "vmtap1"));
  crostini->OnShillDefaultLogicalDeviceChanged(nullptr, &eth0_dev);
  Mock::VerifyAndClearExpectations(datapath_.get());
  Mock::VerifyAndClearExpectations(forwarding_service_.get());
}

TEST_F(CrostiniServiceTest, VMTypeConversions) {
  EXPECT_EQ(TrafficSource::kCrostiniVM,
            CrostiniService::TrafficSourceFromVMType(
                CrostiniService::VMType::kTermina));

  EXPECT_EQ(GuestMessage::TERMINA_VM,
            CrostiniService::GuestMessageTypeFromVMType(
                CrostiniService::VMType::kTermina));

  EXPECT_EQ(AddressManager::GuestType::kTerminaVM,
            CrostiniService::AddressManagingTypeFromVMType(
                CrostiniService::VMType::kTermina));
}

TEST_F(CrostiniServiceTest, ConvertTerminaDevice) {
  auto ipv4_subnet =
      addr_mgr_->AllocateIPv4Subnet(AddressManager::GuestType::kTerminaVM);
  auto lxd_subnet =
      addr_mgr_->AllocateIPv4Subnet(AddressManager::GuestType::kLXDContainer);
  auto expected_host_ipv4 =
      ipv4_subnet->CIDRAtOffset(1)->address().ToInAddr().s_addr;
  auto expected_guest_ipv4 =
      ipv4_subnet->CIDRAtOffset(2)->address().ToInAddr().s_addr;
  auto expected_base_cidr = ipv4_subnet->base_cidr();
  auto termina_device = std::make_unique<CrostiniService::CrostiniDevice>(
      CrostiniService::VMType::kTermina, "vmtap0", std::move(ipv4_subnet),
      std::move(lxd_subnet));

  NetworkDevice proto_device;
  termina_device->ConvertToProto(&proto_device);
  EXPECT_EQ("vmtap0", proto_device.ifname());
  // Convention for Crostini Devices is to reuse the virtual interface name in
  // place of the interface name of the upstream network used by ARC Devices.
  EXPECT_EQ("vmtap0", proto_device.phys_ifname());
  EXPECT_EQ("", proto_device.guest_ifname());
  EXPECT_EQ(expected_guest_ipv4, proto_device.ipv4_addr());
  EXPECT_EQ(expected_host_ipv4, proto_device.host_ipv4_addr());
  EXPECT_EQ(expected_base_cidr.address(),
            net_base::IPv4Address::CreateFromBytes(
                proto_device.ipv4_subnet().addr()));
  EXPECT_EQ(expected_base_cidr.prefix_length(),
            proto_device.ipv4_subnet().prefix_len());
  EXPECT_EQ(NetworkDevice::TERMINA_VM, proto_device.guest_type());
}

TEST_F(CrostiniServiceTest, AdbPortForwardingEnabledInDevMode) {
  constexpr uint64_t vm_id = 101;
  ON_CALL(system_, IsDevModeEnabled).WillByDefault(Return(true));
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _)).Times(0);

  auto crostini = NewService();

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap0"));
  EXPECT_CALL(*datapath_, AddIPv4Route).WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule("vmtap0"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule("vmtap0"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap0", true))
      .WillOnce(Return(true));

  ASSERT_NE(nullptr, crostini->Start(vm_id, CrostiniService::VMType::kTermina));
  Mock::VerifyAndClearExpectations(datapath_.get());

  EXPECT_CALL(*datapath_, DeleteAdbPortForwardRule("vmtap0"));
  EXPECT_CALL(*datapath_, DeleteAdbPortAccessRule("vmtap0"));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap0", false))
      .WillOnce(Return(true));
  crostini->Stop(vm_id);
}

TEST_F(CrostiniServiceTest, AdbPortForwardingEnabledWithSideload) {
  constexpr uint64_t vm_id = 101;
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/true);
      }));

  auto crostini = NewService();

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap0"));
  EXPECT_CALL(*datapath_, AddIPv4Route).WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule("vmtap0"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule("vmtap0"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap0", true))
      .WillOnce(Return(true));

  ASSERT_NE(nullptr, crostini->Start(vm_id, CrostiniService::VMType::kTermina));
  Mock::VerifyAndClearExpectations(datapath_.get());

  EXPECT_CALL(*datapath_, DeleteAdbPortForwardRule("vmtap0"));
  EXPECT_CALL(*datapath_, DeleteAdbPortAccessRule("vmtap0"));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap0", false))
      .WillOnce(Return(true));
  crostini->Stop(vm_id);
}

TEST_F(CrostiniServiceTest, AdbPortForwardingDisabledWithoutDevModeOrSideload) {
  constexpr uint64_t vm_id = 101;
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/false);
      }));

  auto crostini = NewService();

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap0"));
  EXPECT_CALL(*datapath_, AddIPv4Route).WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule).Times(0);
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule).Times(0);
  EXPECT_CALL(*datapath_, SetRouteLocalnet).Times(0);

  ASSERT_NE(nullptr, crostini->Start(vm_id, CrostiniService::VMType::kTermina));
  Mock::VerifyAndClearExpectations(datapath_.get());

  EXPECT_CALL(*datapath_, DeleteAdbPortForwardRule).Times(0);
  EXPECT_CALL(*datapath_, DeleteAdbPortAccessRule).Times(0);
  EXPECT_CALL(*datapath_, SetRouteLocalnet).Times(0);
  crostini->Stop(vm_id);
}

TEST_F(CrostiniServiceTest, AdbPortForwardingQueriedLazilyAndCachedOnStart) {
  constexpr uint64_t vm_id1 = 101;
  constexpr uint64_t vm_id2 = 102;
  // Construction must not query D-Bus (avoids caching pre-OOBE false at boot).
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _)).Times(0);
  auto crostini = NewService();
  Mock::VerifyAndClearExpectations(mock_proxy_.get());

  // First Start() queries QueryAdbSideload once and caches the enabled result.
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/true);
      }));

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap0"));
  EXPECT_CALL(*datapath_, AddIPv4Route).WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule("vmtap0"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule("vmtap0"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap0", true))
      .WillOnce(Return(true));

  ASSERT_NE(nullptr,
            crostini->Start(vm_id1, CrostiniService::VMType::kTermina));
  Mock::VerifyAndClearExpectations(datapath_.get());

  // Subsequent Start() reuses the cached enabled status without another D-Bus
  // query.
  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap1"));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule("vmtap1"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule("vmtap1"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap1", true))
      .WillOnce(Return(true));

  ASSERT_NE(nullptr,
            crostini->Start(vm_id2, CrostiniService::VMType::kBruschetta));
  Mock::VerifyAndClearExpectations(datapath_.get());

  EXPECT_CALL(*datapath_, DeleteAdbPortForwardRule("vmtap0"));
  EXPECT_CALL(*datapath_, DeleteAdbPortAccessRule("vmtap0"));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap0", false))
      .WillOnce(Return(true));
  crostini->Stop(vm_id1);

  EXPECT_CALL(*datapath_, DeleteAdbPortForwardRule("vmtap1"));
  EXPECT_CALL(*datapath_, DeleteAdbPortAccessRule("vmtap1"));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap1", false))
      .WillOnce(Return(true));
  crostini->Stop(vm_id2);
}

TEST_F(CrostiniServiceTest,
       AdbPortForwardingRequeriedOnSecondStartEnablesExistingVm) {
  constexpr uint64_t vm_id1 = 101;
  constexpr uint64_t vm_id2 = 102;
  // First VM Start() observes false, then second VM Start() observes true and
  // retroactively enables forwarding on the already-running VM as well as the
  // new VM without double-starting either.
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/false);
      }))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/true);
      }));

  auto crostini = NewService();

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap0"));
  EXPECT_CALL(*datapath_, AddIPv4Route).WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule).Times(0);
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule).Times(0);
  EXPECT_CALL(*datapath_, SetRouteLocalnet).Times(0);

  ASSERT_NE(nullptr,
            crostini->Start(vm_id1, CrostiniService::VMType::kTermina));
  Mock::VerifyAndClearExpectations(datapath_.get());

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap1"));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule("vmtap0"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule("vmtap0"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap0", true))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule("vmtap1"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule("vmtap1"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap1", true))
      .WillOnce(Return(true));

  ASSERT_NE(nullptr,
            crostini->Start(vm_id2, CrostiniService::VMType::kBruschetta));
  Mock::VerifyAndClearExpectations(datapath_.get());

  EXPECT_CALL(*datapath_, DeleteAdbPortForwardRule("vmtap0"));
  EXPECT_CALL(*datapath_, DeleteAdbPortAccessRule("vmtap0"));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap0", false))
      .WillOnce(Return(true));
  crostini->Stop(vm_id1);

  EXPECT_CALL(*datapath_, DeleteAdbPortForwardRule("vmtap1"));
  EXPECT_CALL(*datapath_, DeleteAdbPortAccessRule("vmtap1"));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap1", false))
      .WillOnce(Return(true));
  crostini->Stop(vm_id2);
}

TEST_F(CrostiniServiceTest, AdbPortForwardingRecoversAfterTransientDbusError) {
  constexpr uint64_t vm_id1 = 101;
  constexpr uint64_t vm_id2 = 102;
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
      .WillOnce(Return(base::unexpected(
          dbus::Error(DBUS_ERROR_NO_REPLY, "Transient error"))))
      .WillOnce(Invoke([](dbus::MethodCall* method_call, int) {
        return CreateAdbSideloadResponse(method_call, /*enabled=*/true);
      }));

  auto crostini = NewService();

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap0"));
  EXPECT_CALL(*datapath_, AddIPv4Route).WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule).Times(0);
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule).Times(0);
  EXPECT_CALL(*datapath_, SetRouteLocalnet).Times(0);

  ASSERT_NE(nullptr,
            crostini->Start(vm_id1, CrostiniService::VMType::kTermina));
  Mock::VerifyAndClearExpectations(datapath_.get());

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap1"));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule("vmtap0"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule("vmtap0"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap0", true))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule("vmtap1"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule("vmtap1"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap1", true))
      .WillOnce(Return(true));

  ASSERT_NE(nullptr,
            crostini->Start(vm_id2, CrostiniService::VMType::kBruschetta));
}

TEST_F(CrostiniServiceTest, AdbPortForwardingHandlesMalformedDbusResponse) {
  constexpr uint64_t vm_id1 = 101;
  constexpr uint64_t vm_id2 = 102;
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

  auto crostini = NewService();

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap0"));
  EXPECT_CALL(*datapath_, AddIPv4Route).WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule).Times(0);
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule).Times(0);
  EXPECT_CALL(*datapath_, SetRouteLocalnet).Times(0);

  ASSERT_NE(nullptr,
            crostini->Start(vm_id1, CrostiniService::VMType::kTermina));
  Mock::VerifyAndClearExpectations(datapath_.get());

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap1"));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule("vmtap0"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule("vmtap0"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap0", true))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortForwardRule("vmtap1"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, AddAdbPortAccessRule("vmtap1"))
      .WillOnce(Return(true));
  EXPECT_CALL(*datapath_, SetRouteLocalnet("vmtap1", true))
      .WillOnce(Return(true));

  ASSERT_NE(nullptr,
            crostini->Start(vm_id2, CrostiniService::VMType::kBruschetta));
}

TEST_F(CrostiniServiceTest, UpdateDeviceIPConfig) {
  constexpr uint64_t vm_id = 101;
  auto crostini = NewService();

  // Updates before any default logical device is set are ignored.
  ShillClient::Device eth0_dev;
  eth0_dev.ifname = "eth0";
  eth0_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::1/64")};
  crostini->UpdateDeviceIPConfig(eth0_dev);

  ShillClient::Device wlan0_dev;
  wlan0_dev.ifname = "wlan0";
  crostini->OnShillDefaultLogicalDeviceChanged(&wlan0_dev, nullptr);

  // Updates for the default logical device refresh the cached IPConfig.
  const auto expected_ipv6 =
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1234/64");
  wlan0_dev.network_config.ipv6_addresses = {expected_ipv6};
  crostini->UpdateDeviceIPConfig(wlan0_dev);

  // Subsequent updates for non-default devices must not overwrite the cached
  // default logical device.
  crostini->UpdateDeviceIPConfig(eth0_dev);

  EXPECT_CALL(*datapath_, AddTunTap("", _, _, "crosvm", DeviceMode::kTap))
      .WillOnce(Return("vmtap0"));
  EXPECT_CALL(*datapath_, AddIPv4Route).WillOnce(Return(true));
  EXPECT_CALL(
      *forwarding_service_,
      StartGuestIPv6NDPForwarding(
          testing::AllOf(
              ShillDeviceHasInterfaceName("wlan0"),
              testing::Field(
                  &ShillClient::Device::network_config,
                  testing::Field(&net_base::NetworkConfig::ipv6_addresses,
                                 testing::ElementsAre(expected_ipv6)))),
          "vmtap0", Eq(std::nullopt), Eq(std::nullopt)));

  ASSERT_NE(nullptr, crostini->Start(vm_id, CrostiniService::VMType::kTermina));
}

}  // namespace
}  // namespace patchpanel
