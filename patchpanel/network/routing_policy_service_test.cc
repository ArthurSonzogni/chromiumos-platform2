// Copyright 2023 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "patchpanel/network/routing_policy_service.h"

#include <linux/fib_rules.h>
#include <linux/rtnetlink.h>
#include <sys/socket.h>

#include <base/memory/ptr_util.h>
#include <chromeos/net-base/ip_address.h>
#include <chromeos/net-base/mock_rtnl_handler.h>

using testing::_;
using testing::Field;
using testing::Invoke;
using testing::Return;
using testing::StrictMock;
using testing::Test;
using testing::UnorderedElementsAre;
using testing::WithArg;

namespace patchpanel {

class RoutingPolicyServiceTest : public Test {
 public:
  void SetUp() override {
    // Using `new` to access a non-public constructor.
    rule_table_ =
        base::WrapUnique<RoutingPolicyService>(new RoutingPolicyService());
    rule_table_->rtnl_handler_ = &rtnl_handler_;
    ON_CALL(rtnl_handler_, DoSendMessage).WillByDefault(Return(true));
  }

  int CountRoutingPolicyEntries();

  auto MatchesRuleMessage(net_base::RTNLMessage::Mode mode,
                          const RoutingPolicyEntry& expected) {
    return testing::Truly(
        [this, mode, expected](const net_base::RTNLMessage* msg) {
          return msg && msg->mode() == mode &&
                 rule_table_->ParseRoutingPolicyMessage(*msg) == expected;
        });
  }

  const std::vector<RoutingPolicyEntry>& GetRules(int iface_id) {
    return rule_table_->policy_tables_[iface_id];
  }

 protected:
  std::unique_ptr<RoutingPolicyService> rule_table_;
  StrictMock<net_base::MockRTNLHandler> rtnl_handler_;
};

int RoutingPolicyServiceTest::CountRoutingPolicyEntries() {
  int count = 0;
  for (const auto& table : rule_table_->policy_tables_) {
    for (auto nent = table.second.begin(); nent != table.second.end(); nent++) {
      count++;
    }
  }
  return count;
}

TEST_F(RoutingPolicyServiceTest, PolicyRuleAddFlush) {
  // Expect the tables to be empty by default.
  EXPECT_EQ(CountRoutingPolicyEntries(), 0);

  const int iface_id0 = 3;
  const int iface_id1 = 4;

  EXPECT_CALL(rtnl_handler_, DoSendMessage(_, _)).WillOnce(Return(true));
  auto rule = RoutingPolicyEntry(net_base::IPFamily::kIPv4);
  rule.priority = 100;
  rule.table = 1001;
  rule.uid_range = fib_rule_uid_range{1000, 2000};
  EXPECT_TRUE(rule_table_->AddRule(iface_id0, rule));
  EXPECT_EQ(CountRoutingPolicyEntries(), 1);

  EXPECT_CALL(rtnl_handler_, DoSendMessage(_, _)).WillOnce(Return(true));
  rule = RoutingPolicyEntry(net_base::IPFamily::kIPv4);
  rule.priority = 101;
  rule.table = 1002;
  rule.iif_name = "arcbr0";
  EXPECT_TRUE(rule_table_->AddRule(iface_id0, rule));
  EXPECT_EQ(CountRoutingPolicyEntries(), 2);

  EXPECT_CALL(rtnl_handler_, DoSendMessage(_, _)).WillOnce(Return(true));
  rule = RoutingPolicyEntry(net_base::IPFamily::kIPv4);
  rule.priority = 102;
  rule.table = 1003;
  rule.uid_range = fib_rule_uid_range{100, 101};
  EXPECT_TRUE(rule_table_->AddRule(iface_id1, rule));
  EXPECT_EQ(CountRoutingPolicyEntries(), 3);

  EXPECT_CALL(rtnl_handler_, DoSendMessage(_, _))
      .Times(2)
      .WillRepeatedly(Return(true));
  rule_table_->FlushRules(iface_id0);
  EXPECT_EQ(CountRoutingPolicyEntries(), 1);

  EXPECT_CALL(rtnl_handler_, DoSendMessage(_, _)).WillOnce(Return(true));
  rule_table_->FlushRules(iface_id1);
  EXPECT_EQ(CountRoutingPolicyEntries(), 0);
}

TEST_F(RoutingPolicyServiceTest, SetRulesDiffsAndAddsBeforeDeleting) {
  const int iface_id = 3;

  auto rule1 = RoutingPolicyEntry(net_base::IPFamily::kIPv4);
  rule1.priority = 100;
  rule1.table = 1001;
  rule1.iif_name = "wlan0";

  auto rule2 = RoutingPolicyEntry(net_base::IPFamily::kIPv6);
  rule2.priority = 101;
  rule2.table = 1001;
  rule2.oif_name = "wlan0";

  auto rule3 = RoutingPolicyEntry(net_base::IPFamily::kIPv6);
  rule3.priority = 102;
  rule3.table = 1001;
  rule3.src = *net_base::IPCIDR::CreateFromCIDRString("2001:db8::1/128");

  // Initial SetRules adds rule1 and rule2 (and deduplicates repeated rule1).
  {
    testing::InSequence seq;
    EXPECT_CALL(
        rtnl_handler_,
        DoSendMessage(
            MatchesRuleMessage(net_base::RTNLMessage::kModeAdd, rule1), _))
        .WillOnce(Return(true));
    EXPECT_CALL(
        rtnl_handler_,
        DoSendMessage(
            MatchesRuleMessage(net_base::RTNLMessage::kModeAdd, rule2), _))
        .WillOnce(Return(true));
  }
  EXPECT_TRUE(rule_table_->SetRules(iface_id, {rule1, rule2, rule1}));
  EXPECT_THAT(GetRules(iface_id), UnorderedElementsAre(rule1, rule2));

  // Re-applying the same rules in a different order sends no RTNL messages.
  EXPECT_CALL(rtnl_handler_, DoSendMessage(_, _)).Times(0);
  EXPECT_TRUE(rule_table_->SetRules(iface_id, {rule2, rule1}));
  EXPECT_THAT(GetRules(iface_id), UnorderedElementsAre(rule1, rule2));

  // Updating from {rule1, rule2} to {rule2, rule3} adds rule3 BEFORE deleting
  // rule1, and leaves rule2 untouched.
  {
    testing::InSequence seq;
    EXPECT_CALL(
        rtnl_handler_,
        DoSendMessage(
            MatchesRuleMessage(net_base::RTNLMessage::kModeAdd, rule3), _))
        .WillOnce(Return(true));
    EXPECT_CALL(
        rtnl_handler_,
        DoSendMessage(
            MatchesRuleMessage(net_base::RTNLMessage::kModeDelete, rule1), _))
        .WillOnce(Return(true));
  }
  EXPECT_TRUE(rule_table_->SetRules(iface_id, {rule2, rule3}));
  EXPECT_THAT(GetRules(iface_id), UnorderedElementsAre(rule2, rule3));

  // Setting an empty rule set deletes the remaining 2 rules.
  EXPECT_CALL(
      rtnl_handler_,
      DoSendMessage(
          MatchesRuleMessage(net_base::RTNLMessage::kModeDelete, rule2), _))
      .WillOnce(Return(true));
  EXPECT_CALL(
      rtnl_handler_,
      DoSendMessage(
          MatchesRuleMessage(net_base::RTNLMessage::kModeDelete, rule3), _))
      .WillOnce(Return(true));
  EXPECT_TRUE(rule_table_->SetRules(iface_id, {}));
  EXPECT_TRUE(GetRules(iface_id).empty());
}

TEST_F(RoutingPolicyServiceTest, SetRulesPartialFailureKeepsStateConsistent) {
  const int iface_id = 3;

  auto rule1 = RoutingPolicyEntry(net_base::IPFamily::kIPv4);
  rule1.priority = 100;
  rule1.table = 1001;
  rule1.iif_name = "wlan0";

  auto rule2 = RoutingPolicyEntry(net_base::IPFamily::kIPv6);
  rule2.priority = 101;
  rule2.table = 1001;
  rule2.oif_name = "wlan0";

  // Add failure: rule1 succeeds, rule2 fails -> returns false and caches only
  // rule1.
  {
    testing::InSequence seq;
    EXPECT_CALL(
        rtnl_handler_,
        DoSendMessage(
            MatchesRuleMessage(net_base::RTNLMessage::kModeAdd, rule1), _))
        .WillOnce(Return(true));
    EXPECT_CALL(
        rtnl_handler_,
        DoSendMessage(
            MatchesRuleMessage(net_base::RTNLMessage::kModeAdd, rule2), _))
        .WillOnce(Return(false));
  }
  EXPECT_FALSE(rule_table_->SetRules(iface_id, {rule1, rule2}));
  EXPECT_THAT(GetRules(iface_id), UnorderedElementsAre(rule1));

  // Subsequent SetRules retries adding only rule2.
  EXPECT_CALL(
      rtnl_handler_,
      DoSendMessage(MatchesRuleMessage(net_base::RTNLMessage::kModeAdd, rule2),
                    _))
      .WillOnce(Return(true));
  EXPECT_TRUE(rule_table_->SetRules(iface_id, {rule1, rule2}));
  EXPECT_THAT(GetRules(iface_id), UnorderedElementsAre(rule1, rule2));

  // Delete failure: removing rule1 fails -> returns false and retains rule1 in
  // cache so a later SetRules retries deleting it.
  EXPECT_CALL(
      rtnl_handler_,
      DoSendMessage(
          MatchesRuleMessage(net_base::RTNLMessage::kModeDelete, rule1), _))
      .WillOnce(Return(false));
  EXPECT_FALSE(rule_table_->SetRules(iface_id, {rule2}));
  EXPECT_THAT(GetRules(iface_id), UnorderedElementsAre(rule1, rule2));

  // Subsequent SetRules retries deleting rule1.
  EXPECT_CALL(
      rtnl_handler_,
      DoSendMessage(
          MatchesRuleMessage(net_base::RTNLMessage::kModeDelete, rule1), _))
      .WillOnce(Return(true));
  EXPECT_TRUE(rule_table_->SetRules(iface_id, {rule2}));
  EXPECT_THAT(GetRules(iface_id), UnorderedElementsAre(rule2));
}

}  // namespace patchpanel
