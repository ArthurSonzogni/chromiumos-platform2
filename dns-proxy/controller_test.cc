// Copyright 2023 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "dns-proxy/controller.h"

#include <memory>
#include <set>
#include <string>
#include <utility>

#include <chromeos/patchpanel/mock_message_dispatcher.h>
#include <google/protobuf/message_lite.h>
#include <gtest/gtest.h>

#include "dns-proxy/ipc.pb.h"
#include "dns-proxy/mock_resolv_conf.h"

using testing::Test;

namespace dns_proxy {

using testing::_;
using testing::ElementsAre;
using testing::IsEmpty;

class ControllerTest : public Test {
 public:
  void SetUp() override {
    auto resolv_conf = std::make_unique<MockResolvConf>();
    resolv_conf_ptr_ = resolv_conf.get();
    controller_ = std::make_unique<Controller>(std::move(resolv_conf));
  }

 protected:
  MockResolvConf* resolv_conf_ptr_;
  std::unique_ptr<Controller> controller_;
};

TEST_F(ControllerTest, SetProxyAddrs) {
  ProxyMessage proxy_msg;
  proxy_msg.set_type(ProxyMessage::SET_ADDRS);
  proxy_msg.add_addrs("100.115.92.100");
  proxy_msg.add_addrs("::1");
  SubprocessMessage msg;
  *msg.mutable_proxy_message() = proxy_msg;
  EXPECT_CALL(*resolv_conf_ptr_,
              SetDNSProxyAddresses(ElementsAre("100.115.92.100", "::1")));
  Controller::ProxyProc proc(Proxy::Type::kSystem, /*ifname=*/"");
  controller_->OnMessage(proc, msg);
}

TEST_F(ControllerTest, ClearProxyAddrs) {
  ProxyMessage proxy_msg;
  proxy_msg.set_type(ProxyMessage::CLEAR_ADDRS);
  SubprocessMessage msg;
  *msg.mutable_proxy_message() = proxy_msg;
  EXPECT_CALL(*resolv_conf_ptr_, SetDNSProxyAddresses(IsEmpty()));
  Controller::ProxyProc proc(Proxy::Type::kSystem, /*ifname=*/"");
  controller_->OnMessage(proc, msg);
}

TEST_F(ControllerTest, ProxyProcOrdering) {
  Controller::ProxyProc system_eth0(Proxy::Type::kSystem, "eth0");
  Controller::ProxyProc arc_empty(Proxy::Type::kARC, "");
  Controller::ProxyProc arc_wlan0(Proxy::Type::kARC, "wlan0");

  // Strict weak ordering must hold even when type and ifname orderings oppose.
  EXPECT_TRUE(system_eth0 < arc_empty);
  EXPECT_FALSE(arc_empty < system_eth0);
  EXPECT_TRUE(arc_empty < arc_wlan0);
  EXPECT_FALSE(arc_wlan0 < arc_empty);

  std::set<Controller::ProxyProc> procs = {system_eth0, arc_empty, arc_wlan0};
  EXPECT_EQ(procs.size(), 3u);
  EXPECT_NE(procs.find(system_eth0), procs.end());
  EXPECT_NE(procs.find(arc_empty), procs.end());
  EXPECT_NE(procs.find(arc_wlan0), procs.end());

  // |pid| is ignored when comparing ProxyProc keys.
  Controller::ProxyProc with_pid(Proxy::Type::kARC, "wlan0");
  with_pid.pid = 1234;
  EXPECT_FALSE(arc_wlan0 < with_pid);
  EXPECT_FALSE(with_pid < arc_wlan0);
  EXPECT_NE(procs.find(with_pid), procs.end());
}

}  // namespace dns_proxy
