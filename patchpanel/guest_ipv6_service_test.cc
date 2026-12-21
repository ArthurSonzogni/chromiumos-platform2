// Copyright 2022 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "patchpanel/guest_ipv6_service.h"

#include <optional>
#include <string>
#include <vector>

#include <chromeos/net-base/technology.h>
#include <dbus/object_path.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "patchpanel/fake_process_runner.h"
#include "patchpanel/mock_datapath.h"
#include "patchpanel/mock_system.h"
#include "patchpanel/noop_subprocess_controller.h"
#include "patchpanel/shill_client.h"

using testing::_;
using testing::Args;
using testing::NiceMock;
using testing::Return;

namespace patchpanel {
namespace {

class GuestIPv6ServiceUnderTest : public GuestIPv6Service {
 public:
  GuestIPv6ServiceUnderTest(SubprocessControllerInterface* nd_proxy,
                            Datapath* datapath,
                            System* system)
      : GuestIPv6Service(nd_proxy, datapath, system) {}

  MOCK_METHOD(void,
              SendNDProxyControl,
              (NDProxyControlMessage::NDProxyRequestType type,
               int32_t if_id_primary,
               int32_t if_id_secondary),
              (override));
  MOCK_METHOD(bool,
              StartRAServer,
              (const std::string& ifname,
               const net_base::IPv6CIDR& prefix,
               const std::vector<std::string>& rdnss,
               const std::optional<int>& mtu,
               const std::optional<int>& hop_limit),
              (override));
  MOCK_METHOD(bool, StopRAServer, (const std::string& ifname), (override));

  void FakeNDProxyNeighborDetectionSignal(
      int if_id, const net_base::IPv6Address& ip6addr) {
    NeighborDetectedSignal msg;
    msg.set_if_id(if_id);
    msg.set_ip(ip6addr.ToByteString());
    NDProxySignalMessage nm;
    *nm.mutable_neighbor_detected_signal() = msg;
    FeedbackMessage fm;
    *fm.mutable_ndproxy_signal() = nm;
    OnNDProxyMessage(fm);
  }

  void TriggerCreateConfigFile(const std::string& ifname,
                               const net_base::IPv6CIDR& prefix,
                               const std::vector<std::string>& rdnss,
                               const std::optional<int>& mtu,
                               const std::optional<int>& hop_limit) {
    GuestIPv6Service::CreateConfigFile(ifname, prefix, rdnss, mtu, hop_limit);
  }
};

ShillClient::Device MakeFakeShillDevice(const std::string& ifname,
                                        int ifindex) {
  ShillClient::Device dev;
  dev.technology = net_base::Technology::kEthernet;
  dev.ifindex = ifindex;
  dev.ifname = ifname;
  dev.service_path = "/service/" + std::to_string(ifindex);
  return dev;
}

class GuestIPv6ServiceTest : public ::testing::Test {
 protected:
  GuestIPv6ServiceTest()
      : datapath_(&process_runner_, &system_),
        target_(&nd_proxy_, &datapath_, &system_) {
    ON_CALL(datapath_, MaskInterfaceFlags).WillByDefault(Return(true));
  }

  FakeProcessRunner process_runner_;
  NiceMock<MockSystem> system_;
  NiceMock<MockDatapath> datapath_;
  NoopSubprocessController nd_proxy_;
  GuestIPv6ServiceUnderTest target_;
};

TEST_F(GuestIPv6ServiceTest, SingleUpstreamSingleDownstream) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  EXPECT_CALL(system_, IfNametoindex("up1")).WillOnce(Return(1));
  EXPECT_CALL(system_, IfNametoindex("down1")).WillOnce(Return(101));
  EXPECT_CALL(datapath_, MaskInterfaceFlagsAtomic("up1", IFF_ALLMULTI, 0))
      .WillOnce(Return(true));
  EXPECT_CALL(datapath_, MaskInterfaceFlags("down1", IFF_ALLMULTI, 0))
      .WillOnce(Return(true));

  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 101));
  target_.StartForwarding(up1_dev, "down1");

  // This should work even IfNametoindex is returning 0 (netdevices can be
  // already gone when StopForwarding() being called).
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(0));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(0));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 101));
  target_.StopForwarding(up1_dev, "down1");

  EXPECT_CALL(system_, IfNametoindex("up1")).WillOnce(Return(1));
  EXPECT_CALL(system_, IfNametoindex("down1")).WillOnce(Return(101));
  EXPECT_CALL(datapath_, MaskInterfaceFlagsAtomic("up1", IFF_ALLMULTI, 0))
      .WillOnce(Return(true));
  EXPECT_CALL(datapath_, MaskInterfaceFlags("down1", IFF_ALLMULTI, 0))
      .WillOnce(Return(true));
  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 101));
  target_.StartForwarding(up1_dev, "down1");

  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 101));
  target_.StopUplink(up1_dev);
}

MATCHER_P2(AreTheseTwo, a, b, "") {
  return (a == std::get<0>(arg) && b == std::get<1>(arg)) ||
         (b == std::get<0>(arg) && a == std::get<1>(arg));
}

TEST_F(GuestIPv6ServiceTest, MultipleUpstreamMultipleDownstream) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  auto up2_dev = MakeFakeShillDevice("up2", 2);
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("up2")).WillByDefault(Return(2));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfNametoindex("down2")).WillByDefault(Return(102));
  ON_CALL(system_, IfNametoindex("down3")).WillByDefault(Return(103));

  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 101));
  target_.StartForwarding(up1_dev, "down1");
  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 2, 102));
  target_.StartForwarding(up2_dev, "down2");

  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 103));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .With(Args<1, 2>(AreTheseTwo(101, 103)));
  target_.StartForwarding(up1_dev, "down3");

  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(1, 103)));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(101, 103)));
  target_.StopForwarding(up1_dev, "down3");

  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 2, 103));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .With(Args<1, 2>(AreTheseTwo(102, 103)));
  target_.StartForwarding(up2_dev, "down3");

  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(2, 102)));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(2, 103)));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(102, 103)));
  target_.StopUplink(up2_dev);
}

TEST_F(GuestIPv6ServiceTest, AdditionalDatapathSetup) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));

  // StartForwarding() and OnUplinkIPv6Changed() can be triggered in different
  // order in different scenario so we need to verify both.
  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 101));
  target_.StartForwarding(up1_dev, "down1");

  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);

  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));

  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(1, 101)));
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:100::1234")));
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:100::abcd/128")));
  target_.StopForwarding(up1_dev, "down1");

  // OnUplinkIPv6Changed -> StartForwarding
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);

  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 101));
  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:200::1234")))
      .WillOnce(Return(true));
  target_.StartForwarding(up1_dev, "down1");

  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:200::1234")))
      .WillOnce(Return(true));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:200::abcd"));

  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::9876/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:200::1234")))
      .WillOnce(Return(true));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:200::9876"));

  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(1, 101)));
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:200::abcd/128")));
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:200::9876/128")));
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:200::1234")));
  target_.StopUplink(up1_dev);
}

TEST_F(GuestIPv6ServiceTest, ARCSleepMode) {
  // Preparation
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::1234/64")};
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));
  EXPECT_CALL(datapath_, MaskInterfaceFlagsAtomic("up1", IFF_ALLMULTI, 0))
      .WillOnce(Return(true));
  EXPECT_CALL(datapath_, MaskInterfaceFlags("down1", IFF_ALLMULTI, 0))
      .WillOnce(Return(true));

  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 101));
  target_.StartForwarding(up1_dev, "down1");

  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:200::abcd"));

  // Start ARC sleep mode
  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_FILTER, 101, 0));
  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "up1", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:200::abcd")))
      .WillOnce(Return(true));
  target_.StartARCPacketFilter({"down1"});

  // Stop ARC sleep mode
  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::STOP_NS_NA_FILTER, 101, 0));
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "up1", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:200::abcd")));
  target_.StopARCPacketFilter();

  // Start ARC sleep mode again, verify that StopForwarding() should remove
  // added neighbor proxy entries.
  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_FILTER, 101, 0));
  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "up1", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:200::abcd")))
      .WillOnce(Return(true));
  target_.StartARCPacketFilter({"down1"});

  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 101));
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:200::1234")));
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "up1", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:200::abcd")));
  target_.StopForwarding(up1_dev, "down1");
}

TEST_F(GuestIPv6ServiceTest, RAServer) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  const std::optional<int> mtu = 1450;
  const std::optional<int> hop_limit = 63;
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfNametoindex("down2")).WillByDefault(Return(102));

  target_.SetForwardMethod(up1_dev,
                           GuestIPv6Service::ForwardMethod::kMethodRAServer);

  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, _, _))
      .Times(0);
  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, _, _))
      .Times(0);
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NEIGHBOR_MONITOR,
                                 101, _));
  target_.StartForwarding(up1_dev, "down1", mtu, hop_limit);

  EXPECT_CALL(target_,
              StartRAServer("down1",
                            *net_base::IPv6CIDR::CreateFromCIDRString(
                                "2001:db8:0:200::/64"),
                            std::vector<std::string>{}, mtu, hop_limit))
      .WillOnce(Return(true));
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);

  EXPECT_CALL(target_,
              StartRAServer("down2",
                            *net_base::IPv6CIDR::CreateFromCIDRString(
                                "2001:db8:0:200::/64"),
                            std::vector<std::string>{}, mtu, hop_limit))
      .WillOnce(Return(true));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .With(Args<1, 2>(AreTheseTwo(101, 102)));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NEIGHBOR_MONITOR,
                                 102, _));
  // The previously set MTU and CurHopLimit should be used when passing
  // std::nullopt.
  target_.StartForwarding(up1_dev, "down2", std::nullopt, std::nullopt);

  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(101, 102)));
  EXPECT_CALL(
      target_,
      SendNDProxyControl(NDProxyControlMessage::STOP_NEIGHBOR_MONITOR, 101, _));
  EXPECT_CALL(target_, StopRAServer("down1")).WillOnce(Return(true));
  EXPECT_CALL(
      target_,
      SendNDProxyControl(NDProxyControlMessage::STOP_NEIGHBOR_MONITOR, 102, _));
  EXPECT_CALL(target_, StopRAServer("down2")).WillOnce(Return(true));
  target_.StopUplink(up1_dev);
}

TEST_F(GuestIPv6ServiceTest, RAServerUplinkIPChange) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  const std::optional<int> mtu = 1450;
  const std::optional<int> hop_limit = 63;
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));

  target_.SetForwardMethod(up1_dev,
                           GuestIPv6Service::ForwardMethod::kMethodRAServer);

  target_.StartForwarding(up1_dev, "down1", mtu, hop_limit);

  EXPECT_CALL(target_,
              StartRAServer("down1",
                            *net_base::IPv6CIDR::CreateFromCIDRString(
                                "2001:db8:0:200::/64"),
                            std::vector<std::string>{}, mtu, hop_limit))
      .WillOnce(Return(true));
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);

  EXPECT_CALL(target_, StopRAServer("down1")).WillOnce(Return(true));
  EXPECT_CALL(target_,
              StartRAServer("down1",
                            *net_base::IPv6CIDR::CreateFromCIDRString(
                                "2001:db8:0:100::/64"),
                            std::vector<std::string>{}, mtu, hop_limit))
      .WillOnce(Return(true));
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/64")};
  target_.OnUplinkIPv6Changed(up1_dev);

  // OnUplinkIPv6Changed should cause existing /128 routes to be updated.
  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::9999/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd")))
      .WillOnce(Return(true));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::9999"));

  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::9999/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);

  EXPECT_CALL(target_, StopRAServer("down1")).WillOnce(Return(true));
  target_.StopUplink(up1_dev);
}

TEST_F(GuestIPv6ServiceTest, RAServerUplinkDNSChange) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  const std::optional<int> mtu = 1450;
  const std::optional<int> hop_limit = 63;
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));

  target_.SetForwardMethod(up1_dev,
                           GuestIPv6Service::ForwardMethod::kMethodRAServer);

  target_.StartForwarding(up1_dev, "down1", mtu, hop_limit);

  EXPECT_CALL(target_,
              StartRAServer("down1",
                            *net_base::IPv6CIDR::CreateFromCIDRString(
                                "2001:db8:0:200::/64"),
                            std::vector<std::string>{}, mtu, hop_limit))
      .WillOnce(Return(true));
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);

  // Update DNS should trigger RA server restart.
  EXPECT_CALL(target_, StopRAServer("down1")).WillOnce(Return(true));
  EXPECT_CALL(
      target_,
      StartRAServer(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::/64"),
          std::vector<std::string>{"2001:db8:0:cafe::2", "2001:db8:0:cafe::3"},
          mtu, hop_limit))
      .WillOnce(Return(true));
  up1_dev.network_config.dns_servers = {
      *net_base::IPAddress::CreateFromString("2001:db8:0:cafe::2"),
      *net_base::IPAddress::CreateFromString("2001:db8:0:cafe::3")};
  target_.UpdateUplinkIPv6DNS(up1_dev);

  // If the content of DNS did not change, no restart should be triggered.
  EXPECT_CALL(target_, StopRAServer).Times(0);
  EXPECT_CALL(target_, StartRAServer).Times(0);
  up1_dev.network_config.dns_servers = {
      *net_base::IPAddress::CreateFromString("2001:db8:0:cafe::3"),
      *net_base::IPAddress::CreateFromString("2001:db8:0:cafe::2")};
  target_.UpdateUplinkIPv6DNS(up1_dev);

  // Removal of a DNS address should trigger RA server restart.
  EXPECT_CALL(target_, StopRAServer("down1")).WillOnce(Return(true));
  EXPECT_CALL(
      target_,
      StartRAServer(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::/64"),
          std::vector<std::string>{"2001:db8:0:cafe::3"}, mtu, hop_limit))
      .WillOnce(Return(true));
  up1_dev.network_config.dns_servers = {
      *net_base::IPAddress::CreateFromString("2001:db8:0:cafe::3")};
  target_.UpdateUplinkIPv6DNS(up1_dev);

  EXPECT_CALL(target_, StopRAServer("down1")).WillOnce(Return(true));
  target_.StopUplink(up1_dev);
}

TEST_F(GuestIPv6ServiceTest, SetMethodOnTheFly) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  const std::optional<int> mtu = 1450;
  const std::optional<int> hop_limit = 63;
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));

  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);

  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 101));
  target_.StartForwarding(up1_dev, "down1", mtu, hop_limit);

  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 101));
  EXPECT_CALL(target_,
              StartRAServer("down1",
                            *net_base::IPv6CIDR::CreateFromCIDRString(
                                "2001:db8:0:200::/64"),
                            std::vector<std::string>{}, mtu, hop_limit))
      .WillOnce(Return(true));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NEIGHBOR_MONITOR,
                                 101, _));
  target_.SetForwardMethod(up1_dev,
                           GuestIPv6Service::ForwardMethod::kMethodRAServer);

  EXPECT_CALL(target_, StopRAServer("down1")).WillOnce(Return(true));
  EXPECT_CALL(
      target_,
      SendNDProxyControl(NDProxyControlMessage::STOP_NEIGHBOR_MONITOR, 101, _));
  target_.StopForwarding(up1_dev, "down1");
}

TEST_F(GuestIPv6ServiceTest, HasDelegatedPrefix) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:300::2/128")};
  up1_dev.network_config.ipv6_delegated_prefixes = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:300::/64")};
  const std::optional<int> mtu = 1450;
  const std::optional<int> hop_limit = 63;
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));

  EXPECT_CALL(target_,
              StartRAServer("down1",
                            *net_base::IPv6CIDR::CreateFromCIDRString(
                                "2001:db8:0:300::/64"),
                            std::vector<std::string>{}, mtu, hop_limit))
      .WillOnce(Return(true));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NEIGHBOR_MONITOR,
                                 101, _));
  target_.StartForwarding(up1_dev, "down1", mtu, hop_limit);

  EXPECT_CALL(target_, StopRAServer("down1")).WillOnce(Return(true));
  EXPECT_CALL(
      target_,
      SendNDProxyControl(NDProxyControlMessage::STOP_NEIGHBOR_MONITOR, 101, _));
  target_.StopForwarding(up1_dev, "down1");
}

TEST_F(GuestIPv6ServiceTest, HasDelegatedPrefixAftertartForwarding) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  const std::optional<int> mtu = 1450;
  const std::optional<int> hop_limit = 63;
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));

  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 101));
  target_.StartForwarding(up1_dev, "down1", mtu, hop_limit);

  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 101));
  EXPECT_CALL(target_,
              StartRAServer("down1",
                            *net_base::IPv6CIDR::CreateFromCIDRString(
                                "2001:db8:0:300::/64"),
                            std::vector<std::string>{}, mtu, hop_limit))
      .WillOnce(Return(true));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NEIGHBOR_MONITOR,
                                 101, _));
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:300::2/128")};
  up1_dev.network_config.ipv6_delegated_prefixes = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:300::/64")};
  target_.OnUplinkIPv6Changed(up1_dev);

  EXPECT_CALL(target_, StopRAServer("down1")).WillOnce(Return(true));
  EXPECT_CALL(
      target_,
      SendNDProxyControl(NDProxyControlMessage::STOP_NEIGHBOR_MONITOR, 101, _));
  target_.StopForwarding(up1_dev, "down1");
}

constexpr char kExpectedConfigFile[] = R"(interface eth0 {
  AdvSendAdvert on;
  prefix fd00::/64 {
    AdvOnLink off;
    AdvAutonomous on;
  };
  AdvLinkMTU 1000;
  AdvCurHopLimit 64;
  RDNSS fd00::1 fd00::2 {};
};
)";

TEST_F(GuestIPv6ServiceTest, CreateConfigFile) {
  EXPECT_CALL(system_, WriteConfigFile(_, kExpectedConfigFile))
      .WillOnce(Return(true));
  target_.TriggerCreateConfigFile(
      "eth0", *net_base::IPv6CIDR::CreateFromCIDRString("fd00::/64"),
      {"fd00::1", "fd00::2"},
      /*mtu=*/1000,
      /*hop_limit*/ 64);
}

TEST_F(GuestIPv6ServiceTest, IgnoreUnknownInterfaceOnNeighborDetected) {
  ON_CALL(system_, IfIndextoname(999)).WillByDefault(Return(""));

  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  target_.FakeNDProxyNeighborDetectionSignal(
      999, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));
}

TEST_F(GuestIPv6ServiceTest, TetheringDownlinkIsolatedFromGuests) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfNametoindex("ap0")).WillByDefault(Return(102));
  ON_CALL(system_, IfNametoindex("down2")).WillByDefault(Return(103));

  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 101));
  target_.StartForwarding(up1_dev, "down1");
  testing::Mock::VerifyAndClearExpectations(&target_);

  // Tethering downlink proxies with uplink, but does NOT mesh with down1.
  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 102));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .Times(0);
  target_.StartForwarding(up1_dev, "ap0", std::nullopt, std::nullopt,
                          /*downlink_is_tethering=*/true);
  testing::Mock::VerifyAndClearExpectations(&target_);

  // New guest downlink meshes with down1, but NOT with ap0.
  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 103));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .With(Args<1, 2>(AreTheseTwo(101, 103)));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .With(Args<1, 2>(AreTheseTwo(102, 103)))
      .Times(0);
  target_.StartForwarding(up1_dev, "down2");
  testing::Mock::VerifyAndClearExpectations(&target_);

  // Switching forward method via OnUplinkIPv6Changed() (delegated prefix ->
  // RA server) preserves ap0's isolation across StopUplink + StartForwarding.
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 101));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 102));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 103));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(101, 103)));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(102, 101)))
      .Times(0);
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(102, 103)))
      .Times(0);
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NEIGHBOR_MONITOR,
                                 101, _));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NEIGHBOR_MONITOR,
                                 102, _));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NEIGHBOR_MONITOR,
                                 103, _));
  EXPECT_CALL(target_, StartRAServer("down1", _, _, _, _))
      .WillOnce(Return(true));
  EXPECT_CALL(target_, StartRAServer("ap0", _, _, _, _)).WillOnce(Return(true));
  EXPECT_CALL(target_, StartRAServer("down2", _, _, _, _))
      .WillOnce(Return(true));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .With(Args<1, 2>(AreTheseTwo(101, 103)));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .With(Args<1, 2>(AreTheseTwo(102, 101)))
      .Times(0);
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .With(Args<1, 2>(AreTheseTwo(102, 103)))
      .Times(0);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:300::2/128")};
  up1_dev.network_config.ipv6_delegated_prefixes = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:300::/64")};
  target_.OnUplinkIPv6Changed(up1_dev);
  testing::Mock::VerifyAndClearExpectations(&target_);

  // Changing forward method via SetForwardMethod() preserves ap0's isolation
  // across StopUplink + StartForwarding.
  EXPECT_CALL(
      target_,
      SendNDProxyControl(NDProxyControlMessage::STOP_NEIGHBOR_MONITOR, 101, _));
  EXPECT_CALL(
      target_,
      SendNDProxyControl(NDProxyControlMessage::STOP_NEIGHBOR_MONITOR, 102, _));
  EXPECT_CALL(
      target_,
      SendNDProxyControl(NDProxyControlMessage::STOP_NEIGHBOR_MONITOR, 103, _));
  EXPECT_CALL(target_, StopRAServer("down1")).WillOnce(Return(true));
  EXPECT_CALL(target_, StopRAServer("ap0")).WillOnce(Return(true));
  EXPECT_CALL(target_, StopRAServer("down2")).WillOnce(Return(true));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(101, 103)));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(102, 101)))
      .Times(0);
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(102, 103)))
      .Times(0);
  EXPECT_CALL(
      target_,
      SendNDProxyControl(
          NDProxyControlMessage::START_NS_NA_RS_RA_MODIFYING_ROUTER_ADDRESS, 1,
          101));
  EXPECT_CALL(
      target_,
      SendNDProxyControl(
          NDProxyControlMessage::START_NS_NA_RS_RA_MODIFYING_ROUTER_ADDRESS, 1,
          102));
  EXPECT_CALL(
      target_,
      SendNDProxyControl(
          NDProxyControlMessage::START_NS_NA_RS_RA_MODIFYING_ROUTER_ADDRESS, 1,
          103));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .With(Args<1, 2>(AreTheseTwo(101, 103)));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .With(Args<1, 2>(AreTheseTwo(102, 101)))
      .Times(0);
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .With(Args<1, 2>(AreTheseTwo(102, 103)))
      .Times(0);
  target_.SetForwardMethod(
      up1_dev, GuestIPv6Service::ForwardMethod::kMethodNDProxyInjectingRA);
  testing::Mock::VerifyAndClearExpectations(&target_);

  // Stopping the tethering downlink itself while guest downlinks are active
  // skips all downlink-to-downlink STOP_PROXY messages.
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 102));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 102, 101))
      .Times(0);
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 102, 103))
      .Times(0);
  target_.StopForwarding(up1_dev, "ap0");
  testing::Mock::VerifyAndClearExpectations(&target_);

  // Re-adding ap0 as a tethering downlink stays isolated.
  EXPECT_CALL(
      target_,
      SendNDProxyControl(
          NDProxyControlMessage::START_NS_NA_RS_RA_MODIFYING_ROUTER_ADDRESS, 1,
          102));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NS_NA, _, _))
      .Times(0);
  target_.StartForwarding(up1_dev, "ap0", std::nullopt, std::nullopt,
                          /*downlink_is_tethering=*/true);
  testing::Mock::VerifyAndClearExpectations(&target_);

  // Stopping a guest downlink while ap0 is active skips STOP_PROXY with ap0.
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 103));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 103, 101));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 103, 102))
      .Times(0);
  target_.StopForwarding(up1_dev, "down2");
  testing::Mock::VerifyAndClearExpectations(&target_);

  // Stopping uplink while down1 and ap0 are active skips downlink STOP_PROXY.
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 101));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 102));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, _, _))
      .With(Args<1, 2>(AreTheseTwo(101, 102)))
      .Times(0);
  target_.StopUplink(up1_dev);
}

TEST_F(GuestIPv6ServiceTest, EnforceSingleUplinkPrefixForDownstreamNeighbors) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1234/64")};
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));

  target_.StartForwarding(up1_dev, "down1");

  // Valid neighbor IP in the same /64 prefix is accepted.
  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));

  // Out-of-prefix neighbor IP (e.g., secondary ULA or arbitrary external IP)
  // is rejected.
  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:200::abcd"));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("fd00::abcd"));

  // Enable ARC sleep mode and verify renumbering to a new /64 prefix removes
  // both the stale /128 route and the offloaded ARC neighbor proxy.
  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "up1", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:100::abcd")))
      .WillOnce(Return(true));
  target_.StartARCPacketFilter({"down1"});

  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:100::abcd/128")));
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:100::1234")));
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "up1", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:100::abcd")));
  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:300::1234")))
      .WillOnce(Return(true));
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:300::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);
}

TEST_F(GuestIPv6ServiceTest, RejectDuplicateAndHostIPDownstreamNeighbors) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1234/64")};
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfNametoindex("down2")).WillByDefault(Return(102));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));
  ON_CALL(system_, IfIndextoname(102)).WillByDefault(Return("down2"));

  target_.StartForwarding(up1_dev, "down1");
  target_.StartForwarding(up1_dev, "down2");

  // Valid neighbor IP on down1 is accepted.
  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));

  // Host's own uplink IP is rejected.
  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234"));

  // Cross-interface hijacking of an IP already registered on down1 is rejected.
  target_.FakeNDProxyNeighborDetectionSignal(
      102, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));

  // Unknown or unforwarded interfaces do not poison downstream_neighbors_ for
  // down2.
  ON_CALL(system_, IfIndextoname(999)).WillByDefault(Return(""));
  target_.FakeNDProxyNeighborDetectionSignal(
      999, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::beef"));
  ON_CALL(system_, IfIndextoname(998)).WillByDefault(Return("unknown0"));
  target_.FakeNDProxyNeighborDetectionSignal(
      998, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::beef"));
  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down2",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::beef/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  target_.FakeNDProxyNeighborDetectionSignal(
      102, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::beef"));

  // Renumbering within the same /64 onto an existing neighbor's IP removes
  // that neighbor's /128 route while updating remaining valid neighbors.
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:100::abcd/128")));
  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down2",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::beef/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd")))
      .WillOnce(Return(true));
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/64")};
  target_.OnUplinkIPv6Changed(up1_dev);
}

TEST_F(GuestIPv6ServiceTest, CrossUplinkHostIPRejectionAndPruning) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1111/64")};
  auto up2_dev = MakeFakeShillDevice("up2", 2);
  up2_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::2222/64")};
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("up2")).WillByDefault(Return(2));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfNametoindex("down2")).WillByDefault(Return(102));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));
  ON_CALL(system_, IfIndextoname(102)).WillByDefault(Return("down2"));

  target_.StartForwarding(up1_dev, "down1");
  target_.StartForwarding(up2_dev, "down2");

  // down1 cannot claim up2's host uplink IP in the same /64.
  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::2222"));

  // Register valid neighbor on down2 and enable ARC sleep-mode packet filter.
  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down2",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::2222")))
      .WillOnce(Return(true));
  target_.FakeNDProxyNeighborDetectionSignal(
      102, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));

  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "up2", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:100::abcd")))
      .WillOnce(Return(true));
  target_.StartARCPacketFilter({"down2"});

  // If another (even unforwarded) uplink acquires an IPv6 address already
  // registered on down2, down2's /128 route and offloaded ARC sleep-mode proxy
  // are pruned.
  auto up3_dev = MakeFakeShillDevice("up3", 3);
  up3_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/64")};
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:100::abcd/128")));
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "up2", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:100::abcd")));
  target_.OnUplinkIPv6Changed(up3_dev);

  // StartForwarding() on another uplink with a colliding IPv6 address also
  // prunes the cached downstream neighbor's /128 route and ARC proxy.
  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down2",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::beef/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::2222")))
      .WillOnce(Return(true));
  target_.FakeNDProxyNeighborDetectionSignal(
      102, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::beef"));

  auto up4_dev = MakeFakeShillDevice("up4", 4);
  up4_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::beef/64")};
  ON_CALL(system_, IfNametoindex("up4")).WillByDefault(Return(4));
  ON_CALL(system_, IfNametoindex("down4")).WillByDefault(Return(104));
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:100::beef/128")));
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "up2", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:100::beef")));
  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "down4", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:100::beef")))
      .WillOnce(Return(true));
  target_.StartForwarding(up4_dev, "down4");
}

TEST_F(GuestIPv6ServiceTest,
       StartForwardingWithEmptyIPv6PreservesCachedUplinkIP) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));

  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);

  // Starting forwarding with a stale device snapshot that has empty
  // ipv6_addresses must fall back to the cached uplink IP instead of erasing
  // it.
  auto stale_up1_dev = MakeFakeShillDevice("up1", 1);
  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  target_.StartForwarding(stale_up1_dev, "down1");

  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));

  // StopUplink() must clear the cached uplink IP so a later StartForwarding()
  // on a re-plugged IPv4-only interface does not resurrect the stale IPv6.
  target_.StopUplink(up1_dev);

  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(_, _)).Times(0);
  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  target_.StartForwarding(stale_up1_dev, "down1");
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::beef"));
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  // StopUplink() must also clear the cached uplink IP when no forwarding
  // record is active (early-return path).
  target_.StopForwarding(stale_up1_dev, "down1");
  target_.OnUplinkIPv6Changed(up1_dev);
  target_.StopUplink(up1_dev);

  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(_, _)).Times(0);
  target_.StartForwarding(stale_up1_dev, "down1");
}

TEST_F(GuestIPv6ServiceTest,
       SetForwardMethodWithEmptyIPv6PreservesCachedUplinkIP) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));

  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);

  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 101));
  target_.StartForwarding(up1_dev, "down1");

  // Switching forward method with a stale device snapshot that has empty
  // ipv6_addresses preserves the cached uplink IP across StopUplink() +
  // StartForwarding().
  auto stale_up1_dev = MakeFakeShillDevice("up1", 1);
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::STOP_PROXY, 1, 101));
  EXPECT_CALL(target_,
              SendNDProxyControl(NDProxyControlMessage::START_NEIGHBOR_MONITOR,
                                 101, _));
  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  EXPECT_CALL(target_, StartRAServer("down1",
                                     *net_base::IPv6CIDR::CreateFromCIDRString(
                                         "2001:db8:0:100::/64"),
                                     std::vector<std::string>{}, _, _))
      .WillOnce(Return(true));
  target_.SetForwardMethod(stale_up1_dev,
                           GuestIPv6Service::ForwardMethod::kMethodRAServer);
  testing::Mock::VerifyAndClearExpectations(&target_);
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  // Switching to kMethodUnknown causes StartForwarding() to return early for
  // all downlinks, even when ipv6_addresses is non-empty; uplink_ips_ must
  // still be preserved for subsequent StartForwarding() calls.
  EXPECT_CALL(target_, StopRAServer("down1")).WillOnce(Return(true));
  EXPECT_CALL(
      target_,
      SendNDProxyControl(NDProxyControlMessage::STOP_NEIGHBOR_MONITOR, 101, _));
  target_.SetForwardMethod(up1_dev,
                           GuestIPv6Service::ForwardMethod::kMethodUnknown);
  testing::Mock::VerifyAndClearExpectations(&target_);

  target_.SetForwardMethod(stale_up1_dev,
                           GuestIPv6Service::ForwardMethod::kMethodNDProxy);
  EXPECT_CALL(target_, SendNDProxyControl(
                           NDProxyControlMessage::START_NS_NA_RS_RA, 1, 101));
  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  target_.StartForwarding(stale_up1_dev, "down1");
}

TEST_F(GuestIPv6ServiceTest, TemporaryUplinkIPv6LossAndRecovery) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1234/64")};
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfNametoindex("down2")).WillByDefault(Return(102));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));
  ON_CALL(system_, IfIndextoname(102)).WillByDefault(Return("down2"));

  target_.StartForwarding(up1_dev, "down1");
  target_.StartForwarding(up1_dev, "down2");

  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down2",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::beef/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));
  target_.FakeNDProxyNeighborDetectionSignal(
      102, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::beef"));
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  // Temporary uplink IPv6 loss removes the routes and moves the neighbors to
  // pending, so returning in the same /64 restores them (b/304887221).
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:100::abcd/128")))
      .Times(1);
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:100::beef/128")))
      .Times(1);
  up1_dev.network_config.ipv6_addresses.clear();
  target_.OnUplinkIPv6Changed(up1_dev);
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::5678")))
      .WillOnce(Return(true));
  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down2",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::beef/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::5678")))
      .WillOnce(Return(true));
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::5678/64")};
  target_.OnUplinkIPv6Changed(up1_dev);
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  // Losing IPv6 again and then tearing down does not double-remove the routes
  // and clears pending_downstream_neighbors_ in both StopForwarding() and
  // StopUplink().
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:100::abcd/128")))
      .Times(1);
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:100::beef/128")))
      .Times(1);
  up1_dev.network_config.ipv6_addresses.clear();
  target_.OnUplinkIPv6Changed(up1_dev);
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  EXPECT_CALL(datapath_, RemoveIPv6HostRoute(_)).Times(0);
  target_.StopForwarding(up1_dev, "down1");
  target_.StopUplink(up1_dev);
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  // Restarting forwarding on the same downlink names and restoring uplink IPv6
  // must not resurrect stale pending neighbors from the previous session.
  target_.StartForwarding(up1_dev, "down1");
  target_.StartForwarding(up1_dev, "down2");
  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::5678/64")};
  target_.OnUplinkIPv6Changed(up1_dev);
}

TEST_F(GuestIPv6ServiceTest, ARCSleepModeTemporaryUplinkIPv6LossAndRecovery) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::1234/64")};
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));

  target_.StartForwarding(up1_dev, "down1");
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:200::abcd"));

  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "up1", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:200::abcd")))
      .WillOnce(Return(true));
  target_.StartARCPacketFilter({"down1"});
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  // Temporary IPv6 loss removes both the /128 route and offloaded proxy.
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:200::1234")));
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "up1", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:200::abcd")));
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:200::abcd/128")));
  up1_dev.network_config.ipv6_addresses.clear();
  target_.OnUplinkIPv6Changed(up1_dev);
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  // Uplink IPv6 recovery in the same /64 restores the /128 route and re-adds
  // the offloaded ARC sleep-mode neighbor proxy.
  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:200::5678")))
      .WillOnce(Return(true));
  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:200::5678")))
      .WillOnce(Return(true));
  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "up1", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:200::abcd")))
      .WillOnce(Return(true));
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:200::5678/64")};
  target_.OnUplinkIPv6Changed(up1_dev);
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  // Temporary IPv6 loss followed by recovery in a different /64 must drop the
  // stale pending neighbor without re-installing its /128 route or ARC proxy.
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:200::5678")));
  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy(
                             "up1", *net_base::IPv6Address::CreateFromString(
                                        "2001:db8:0:200::abcd")));
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:200::abcd/128")));
  up1_dev.network_config.ipv6_addresses.clear();
  target_.OnUplinkIPv6Changed(up1_dev);
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  EXPECT_CALL(datapath_, AddIPv6NeighborProxy(
                             "down1", *net_base::IPv6Address::CreateFromString(
                                          "2001:db8:0:300::5678")))
      .WillOnce(Return(true));
  EXPECT_CALL(datapath_, AddIPv6NeighborProxy("up1", _)).Times(0);
  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:300::5678/64")};
  target_.OnUplinkIPv6Changed(up1_dev);
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  EXPECT_CALL(datapath_, RemoveIPv6NeighborProxy("up1", _)).Times(0);
  target_.StopARCPacketFilter();
}

TEST_F(GuestIPv6ServiceTest, PostponeHostRouteUntilUplinkHasIPv6) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));

  target_.StartForwarding(up1_dev, "down1");

  // Neighbor signals before uplink gets IPv6 must postpone route installation.
  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:200::beef"));

  // Once uplink gets IPv6, only the postponed same-/64 neighbor route is
  // installed (out-of-subnet postponed neighbors are dropped).
  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  EXPECT_CALL(datapath_,
              AddIPv6HostRoute(_,
                               *net_base::IPv6CIDR::CreateFromCIDRString(
                                   "2001:db8:0:200::beef/128"),
                               _))
      .Times(0);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);
}

TEST_F(GuestIPv6ServiceTest, StopForwardingDoesNotRemovePostponedRoutes) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfNametoindex("down2")).WillByDefault(Return(102));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));
  ON_CALL(system_, IfIndextoname(102)).WillByDefault(Return("down2"));

  target_.StartForwarding(up1_dev, "down1");
  target_.StartForwarding(up1_dev, "down2");

  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));
  target_.FakeNDProxyNeighborDetectionSignal(
      102, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::beef"));

  // Neither StopForwarding nor StopUplink may delete routes that were never
  // installed, and both must clear pending_downstream_neighbors_.
  EXPECT_CALL(datapath_, RemoveIPv6HostRoute(_)).Times(0);
  target_.StopForwarding(up1_dev, "down1");
  target_.StopUplink(up1_dev);
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  // Restarting forwarding and acquiring IPv6 must not resurrect the cleared
  // postponed neighbors from the previous session.
  target_.StartForwarding(up1_dev, "down1");
  target_.StartForwarding(up1_dev, "down2");
  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);
}

TEST_F(GuestIPv6ServiceTest, ValidatePostponedNeighborsOnUplinkIPv6Changed) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));

  target_.StartForwarding(up1_dev, "down1");

  // Postpone valid, host-matching, and out-of-prefix IPs before uplink has
  // IPv6.
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234"));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:200::abcd"));

  // Only the valid same-/64 neighbor route is installed (even for /128 uplink).
  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down1",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  EXPECT_CALL(datapath_,
              AddIPv6HostRoute(_,
                               *net_base::IPv6CIDR::CreateFromCIDRString(
                                   "2001:db8:0:100::1234/128"),
                               _))
      .Times(0);
  EXPECT_CALL(datapath_,
              AddIPv6HostRoute(_,
                               *net_base::IPv6CIDR::CreateFromCIDRString(
                                   "2001:db8:0:200::abcd/128"),
                               _))
      .Times(0);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1234/128")};
  target_.OnUplinkIPv6Changed(up1_dev);
}

TEST_F(GuestIPv6ServiceTest,
       PostponedNeighborOnIPv4UplinkDoesNotBlockIPv6Uplink) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  auto up2_dev = MakeFakeShillDevice("up2", 2);
  up2_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::2222/64")};
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("up2")).WillByDefault(Return(2));
  ON_CALL(system_, IfNametoindex("down1")).WillByDefault(Return(101));
  ON_CALL(system_, IfNametoindex("down2")).WillByDefault(Return(102));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("down1"));
  ON_CALL(system_, IfIndextoname(102)).WillByDefault(Return("down2"));

  target_.StartForwarding(up1_dev, "down1");
  target_.StartForwarding(up2_dev, "down2");

  // Unvalidated postponed IP on IPv4-only uplink up1 must not block down2.
  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));

  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "down2",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::2222")))
      .WillOnce(Return(true));
  target_.FakeNDProxyNeighborDetectionSignal(
      102, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));

  // Even if up1 later acquires the same /64 prefix, down1's postponed IP is
  // rejected because down2 already owns it.
  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1111/64")};
  target_.OnUplinkIPv6Changed(up1_dev);
}

TEST_F(GuestIPv6ServiceTest,
       PostponedNeighborCannotBeHijackedBySiblingDownlink) {
  auto up1_dev = MakeFakeShillDevice("up1", 1);
  ON_CALL(system_, IfNametoindex("up1")).WillByDefault(Return(1));
  ON_CALL(system_, IfNametoindex("ap0")).WillByDefault(Return(101));
  ON_CALL(system_, IfNametoindex("vmtap0")).WillByDefault(Return(102));
  ON_CALL(system_, IfIndextoname(101)).WillByDefault(Return("ap0"));
  ON_CALL(system_, IfIndextoname(102)).WillByDefault(Return("vmtap0"));

  target_.StartForwarding(up1_dev, "ap0", std::nullopt, std::nullopt,
                          /*downlink_is_tethering=*/true);
  target_.StartForwarding(up1_dev, "vmtap0");

  // vmtap0 postpones the IP first; ap0 (lexicographically earlier) must not be
  // allowed to queue the same IP and steal it on OnUplinkIPv6Changed().
  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  target_.FakeNDProxyNeighborDetectionSignal(
      102, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "vmtap0",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::1234")))
      .WillOnce(Return(true));
  EXPECT_CALL(datapath_, AddIPv6HostRoute("ap0", _, _)).Times(0);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::1234/64")};
  target_.OnUplinkIPv6Changed(up1_dev);
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  // During a temporary uplink IPv6 outage, vmtap0's IP moves to pending; ap0
  // must still not be able to hijack it before uplink IPv6 returns.
  EXPECT_CALL(datapath_,
              RemoveIPv6HostRoute(*net_base::IPv6CIDR::CreateFromCIDRString(
                  "2001:db8:0:100::abcd/128")))
      .Times(1);
  up1_dev.network_config.ipv6_addresses.clear();
  target_.OnUplinkIPv6Changed(up1_dev);
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  EXPECT_CALL(datapath_, AddIPv6HostRoute(_, _, _)).Times(0);
  target_.FakeNDProxyNeighborDetectionSignal(
      101, *net_base::IPv6Address::CreateFromString("2001:db8:0:100::abcd"));
  testing::Mock::VerifyAndClearExpectations(&datapath_);

  EXPECT_CALL(
      datapath_,
      AddIPv6HostRoute(
          "vmtap0",
          *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::abcd/128"),
          net_base::IPv6Address::CreateFromString("2001:db8:0:100::5678")))
      .WillOnce(Return(true));
  EXPECT_CALL(datapath_, AddIPv6HostRoute("ap0", _, _)).Times(0);
  up1_dev.network_config.ipv6_addresses = {
      *net_base::IPv6CIDR::CreateFromCIDRString("2001:db8:0:100::5678/64")};
  target_.OnUplinkIPv6Changed(up1_dev);
}

}  // namespace
}  // namespace patchpanel
