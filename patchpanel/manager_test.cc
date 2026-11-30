// Copyright 2023 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "patchpanel/manager.h"

#include <string_view>

#include <chromeos/net-base/ip_address.h>
#include <chromeos/net-base/ipv4_address.h>
#include <gtest/gtest.h>
#include <patchpanel/proto_bindings/patchpanel_service.pb.h>

namespace patchpanel {
namespace {

void AddDevice(GetDevicesResponse* response,
               NetworkDevice::GuestType guest_type,
               std::string_view ifname,
               std::string_view host_ipv4) {
  auto* dev = response->add_devices();
  dev->set_guest_type(guest_type);
  dev->set_ifname(std::string(ifname));
  if (!host_ipv4.empty()) {
    dev->set_host_ipv4_addr(
        net_base::IPv4Address::CreateFromString(host_ipv4)->ToInAddr().s_addr);
  }
}

bool CheckRule(SetDnsRedirectionRuleRequest::RuleType type,
               std::string_view input_ifname,
               std::string_view proxy_ip,
               const GetDevicesResponse& devices) {
  SetDnsRedirectionRuleRequest request;
  request.set_type(type);
  request.set_input_ifname(std::string(input_ifname));
  request.set_proxy_address(std::string(proxy_ip));
  const auto addr = net_base::IPAddress::CreateFromString(proxy_ip);
  EXPECT_TRUE(addr.has_value());
  return Manager::IsValidDnsRedirectionRule(request, *addr, devices);
}

TEST(ManagerTest, IsValidDnsRedirectionRule_HostRules) {
  const GetDevicesResponse no_devices;

  EXPECT_TRUE(CheckRule(SetDnsRedirectionRuleRequest::USER, "", "127.0.0.3",
                        no_devices));
  EXPECT_TRUE(CheckRule(SetDnsRedirectionRuleRequest::USER, "", "fd64:ffff::3",
                        no_devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::USER, "", "127.0.0.2",
                         no_devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::USER, "", "203.0.113.7",
                         no_devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::USER, "", "2001:db8::1",
                         no_devices));

  EXPECT_TRUE(CheckRule(SetDnsRedirectionRuleRequest::EXCLUDE_DESTINATION, "",
                        "127.0.0.2", no_devices));
  EXPECT_TRUE(CheckRule(SetDnsRedirectionRuleRequest::EXCLUDE_DESTINATION, "",
                        "fd64:ffff::2", no_devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::EXCLUDE_DESTINATION, "",
                         "127.0.0.3", no_devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::EXCLUDE_DESTINATION, "",
                         "203.0.113.7", no_devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::EXCLUDE_DESTINATION, "",
                         "2001:db8::1", no_devices));

  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::INVALID_RULE_TYPE, "",
                         "127.0.0.3", no_devices));
}

TEST(ManagerTest, IsValidDnsRedirectionRule_DefaultGuest) {
  GetDevicesResponse devices;
  AddDevice(&devices, NetworkDevice::TERMINA_VM, "vmtap0", "100.115.92.25");
  AddDevice(&devices, NetworkDevice::CONNECTED_NS, "arc_ns0", "100.115.92.129");
  AddDevice(&devices, NetworkDevice::ARCVM, "arc_wlan0", "100.115.92.5");
  AddDevice(&devices, NetworkDevice::TERMINA_VM, "vmtap_zero", "");

  // Active Termina VM and ConnectedNamespace host IPv4 and link-local IPv6.
  EXPECT_TRUE(CheckRule(SetDnsRedirectionRuleRequest::DEFAULT, "vmtap0",
                        "100.115.92.25", devices));
  EXPECT_TRUE(CheckRule(SetDnsRedirectionRuleRequest::DEFAULT, "vmtap0",
                        "fe80::1", devices));
  EXPECT_TRUE(CheckRule(SetDnsRedirectionRuleRequest::DEFAULT, "arc_ns0",
                        "100.115.92.129", devices));
  EXPECT_TRUE(CheckRule(SetDnsRedirectionRuleRequest::DEFAULT, "arc_ns0",
                        "fe80::2", devices));

  // External IPs, guest peer IPs, another guest's host IP, and non-link-local
  // IPv6 must all be rejected.
  for (std::string_view invalid :
       {"203.0.113.7", "8.8.8.8", "100.115.92.26", "100.115.92.129",
        "127.0.0.3", "0.0.0.0", "2001:db8::1", "::1", "fd64:ffff::3",
        "fe80:0:0:1::1"}) {
    EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::DEFAULT, "vmtap0",
                           invalid, devices))
        << invalid;
  }

  // ARC devices, unknown/physical interfaces, empty ifname, and devices with
  // unset host IPv4 must be rejected.
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::DEFAULT, "arc_wlan0",
                         "100.115.92.5", devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::DEFAULT, "arc_wlan0",
                         "fe80::1", devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::DEFAULT, "eth0",
                         "100.115.92.25", devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::DEFAULT, "",
                         "100.115.92.25", devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::DEFAULT, "vmtap_zero",
                         "0.0.0.0", devices));
}

TEST(ManagerTest, IsValidDnsRedirectionRule_ArcGuest) {
  GetDevicesResponse devices;
  AddDevice(&devices, NetworkDevice::ARCVM, "arc_wlan0", "100.115.92.5");
  AddDevice(&devices, NetworkDevice::ARC, "arc_eth0", "100.115.92.9");
  AddDevice(&devices, NetworkDevice::TERMINA_VM, "vmtap0", "100.115.92.25");

  EXPECT_TRUE(CheckRule(SetDnsRedirectionRuleRequest::ARC, "arc_wlan0",
                        "100.115.92.5", devices));
  EXPECT_TRUE(CheckRule(SetDnsRedirectionRuleRequest::ARC, "arc_wlan0",
                        "fe80::1", devices));
  EXPECT_TRUE(CheckRule(SetDnsRedirectionRuleRequest::ARC, "arc_eth0",
                        "100.115.92.9", devices));

  for (std::string_view invalid :
       {"203.0.113.7", "100.115.92.6", "100.115.92.9", "127.0.0.2", "0.0.0.0",
        "2001:db8::1", "::1", "fd64:ffff::2"}) {
    EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::ARC, "arc_wlan0",
                           invalid, devices))
        << invalid;
  }

  // Non-ARC devices, unknown interfaces, and empty ifname must be rejected.
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::ARC, "vmtap0",
                         "100.115.92.25", devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::ARC, "vmtap0", "fe80::1",
                         devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::ARC, "arc_wwan0",
                         "100.115.92.5", devices));
  EXPECT_FALSE(CheckRule(SetDnsRedirectionRuleRequest::ARC, "", "100.115.92.5",
                         devices));
}

}  // namespace
}  // namespace patchpanel
