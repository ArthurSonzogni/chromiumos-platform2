// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "net-base/neighbor_prober.h"

#include <memory>

#include <base/test/task_environment.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "net-base/ip_address.h"
#include "net-base/mock_rtnl_handler.h"

namespace net_base {
namespace {

using ::testing::_;
using ::testing::Mock;
using ::testing::Return;
using ::testing::StrictMock;

constexpr int kTestInterfaceIndex = 3;
constexpr base::TimeDelta kInitialDelay = base::Seconds(1);
constexpr base::TimeDelta kProbeInterval = base::Seconds(5);
constexpr int kMaxAttempts = 3;

class NeighborProberTest : public testing::Test {
 protected:
  void SetUp() override {
    prober_ = NeighborProber::Create(kTestInterfaceIndex, &mock_rtnl_handler_);
    ASSERT_NE(prober_, nullptr);
  }

  base::test::TaskEnvironment task_env_{
      base::test::TaskEnvironment::TimeSource::MOCK_TIME};
  StrictMock<MockRTNLHandler> mock_rtnl_handler_;
  std::unique_ptr<NeighborProber> prober_;
};

TEST_F(NeighborProberTest, CreateReturnsNullWhenRtnlHandlerIsNull) {
  EXPECT_EQ(NeighborProber::Create(kTestInterfaceIndex, nullptr), nullptr);
}

TEST_F(NeighborProberTest, ProbeCycleAndExpiration) {
  const IPAddress ipv4_addr = *IPAddress::CreateFromString("192.168.1.1");
  const IPAddress ipv6_addr = *IPAddress::CreateFromString("fe80::1");

  EXPECT_FALSE(prober_->IsProbing());
  EXPECT_TRUE(prober_->Start({ipv4_addr, ipv6_addr}, kProbeInterval,
                             kMaxAttempts, kInitialDelay));
  EXPECT_TRUE(prober_->IsProbing());

  // First probe fires after |kInitialDelay|.
  EXPECT_CALL(mock_rtnl_handler_, ProbeNeighbor(kTestInterfaceIndex, ipv4_addr))
      .WillOnce(Return(true));
  EXPECT_CALL(mock_rtnl_handler_, ProbeNeighbor(kTestInterfaceIndex, ipv6_addr))
      .WillOnce(Return(true));
  task_env_.FastForwardBy(kInitialDelay);
  EXPECT_TRUE(prober_->IsProbing());
  Mock::VerifyAndClearExpectations(&mock_rtnl_handler_);

  // Second and third probes fire every |kProbeInterval|.
  for (int i = 1; i < kMaxAttempts; ++i) {
    EXPECT_CALL(mock_rtnl_handler_,
                ProbeNeighbor(kTestInterfaceIndex, ipv4_addr))
        .WillOnce(Return(true));
    EXPECT_CALL(mock_rtnl_handler_,
                ProbeNeighbor(kTestInterfaceIndex, ipv6_addr))
        .WillOnce(Return(true));
    task_env_.FastForwardBy(kProbeInterval);
    EXPECT_TRUE(prober_->IsProbing());
    Mock::VerifyAndClearExpectations(&mock_rtnl_handler_);
  }

  // One additional |kProbeInterval| after the final probe, the check window
  // expires without sending further probes.
  EXPECT_CALL(mock_rtnl_handler_, ProbeNeighbor(_, _)).Times(0);
  task_env_.FastForwardBy(kProbeInterval);
  EXPECT_FALSE(prober_->IsProbing());
}

TEST_F(NeighborProberTest, StopCancelsPendingProbes) {
  const IPAddress ipv4_addr = *IPAddress::CreateFromString("192.168.1.1");

  EXPECT_TRUE(
      prober_->Start({ipv4_addr}, kProbeInterval, kMaxAttempts, kInitialDelay));
  EXPECT_TRUE(prober_->IsProbing());

  prober_->Stop();
  EXPECT_FALSE(prober_->IsProbing());

  EXPECT_CALL(mock_rtnl_handler_, ProbeNeighbor(_, _)).Times(0);
  task_env_.FastForwardBy(kInitialDelay + kProbeInterval * kMaxAttempts);
}

TEST_F(NeighborProberTest, EmptyAddressesOrInvalidAttemptsDoesNotStart) {
  const IPAddress ipv4_addr = *IPAddress::CreateFromString("192.168.1.1");

  EXPECT_FALSE(prober_->Start({}, kProbeInterval, kMaxAttempts));
  EXPECT_FALSE(prober_->IsProbing());

  EXPECT_FALSE(prober_->Start({ipv4_addr}, kProbeInterval, /*max_attempts=*/0));
  EXPECT_FALSE(prober_->IsProbing());
}

}  // namespace
}  // namespace net_base
