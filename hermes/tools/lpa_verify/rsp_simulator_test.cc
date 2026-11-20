// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "hermes/tools/lpa_verify/rsp_simulator.h"

#include <cstdint>
#include <string>
#include <vector>

#include <google-lpa/lpa/asn1/asn1_decoder.h>
#include <google-lpa/lpa/asn1/asn1_node.h>
#include <google-lpa/lpa/card/tags.h>
#include <google-lpa/lpa/data/rat_der.h>
#include <google-lpa/lpa/util/async_waiter.h>
#include <google-lpa/lpa/util/looper.h>
#include <gtest/gtest.h>

namespace hermes::tools {
namespace {

TEST(RspSimulatorTest, SimulatedSmdpFactoryNormalizesAddressAndPropagates) {
  std::string observed_path;
  lpa::util::AsyncWaiter waiter;
  int got_err = -1;
  {
    lpa::util::Looper exe;
    SimulatedSmdpFactory factory(
        &exe, /*log=*/nullptr,
        [&observed_path](const std::string& path, const std::string& /*req*/,
                         int* code, std::string* body, int* err) {
          observed_path = path;
          *code = 200;
          *body =
              R"({"header":{"functionExecutionStatus":{"status":"Executed-Success"}}})";
          *err = lpa::smdp::SmdpClient::kNoError;
        });
    lpa::proto::EuiccSpecVersion ver;
    ver.set_major(2);
    ver.set_minor(5);
    ver.set_revision(0);
    auto client =
        factory.NewSmdpClient("/certs/test/", "HTTPS://SMDP.Example", ver);
    const auto* sim_client =
        static_cast<const SimulatedSmdpClient*>(client.get());
    EXPECT_EQ(sim_client->smdp_addr(), "smdp.example");
    EXPECT_EQ(sim_client->tls_certs_dir(), "/certs/test/");
    EXPECT_EQ(sim_client->euicc_spec_ver().major(), 2);
    EXPECT_EQ(sim_client->euicc_spec_ver().minor(), 5);

    client->CancelSession(/*transaction_id=*/{0x01, 0x02},
                          /*cancel_session_response=*/{0x30, 0x00}, &exe,
                          [&waiter, &got_err](int err) {
                            got_err = err;
                            waiter.Finish();
                          });
    const bool done = waiter.Wait();
    exe.Stop();
    ASSERT_TRUE(done);
  }
  EXPECT_EQ(got_err, lpa::smdp::SmdpClient::kNoError);
  EXPECT_EQ(observed_path, "/gsma/rsp2/es9plus/cancelSession");
}

TEST(RspSimulatorTest, SimulatedEuiccCardReturnsValidEuiccInfo1AndRat) {
  lpa::util::AsyncWaiter info1_waiter;
  int info1_err = -1;
  lpa::proto::EuiccInfo1 got_info1;
  lpa::util::AsyncWaiter rat_waiter;
  int rat_err = -1;
  std::vector<uint8_t> got_rat;
  int send_apdus_calls = -1;

  {
    lpa::util::Looper exe;
    SimulatedEuiccCard card(&exe, /*log=*/nullptr);

    card.GetEuiccInfo1(&exe, [&info1_waiter, &info1_err, &got_info1](
                                 lpa::proto::EuiccInfo1& info1, int err) {
      info1_err = err;
      got_info1 = info1;
      info1_waiter.Finish();
    });
    const bool info1_done = info1_waiter.Wait();
    if (!info1_done) {
      exe.Stop();
    }
    ASSERT_TRUE(info1_done);

    card.GetRat(&exe, [&rat_waiter, &rat_err, &got_rat](
                          std::vector<uint8_t>& rat, int err) {
      rat_err = err;
      got_rat = rat;
      rat_waiter.Finish();
    });
    const bool rat_done = rat_waiter.Wait();
    exe.Stop();
    ASSERT_TRUE(rat_done);
    send_apdus_calls = card.send_apdus_calls();
  }

  EXPECT_EQ(info1_err, lpa::card::EuiccCard::kNoError);
  EXPECT_EQ(got_info1.euicc_spec_version().major(), 2);
  EXPECT_EQ(got_info1.euicc_spec_version().minor(), 5);
  EXPECT_EQ(rat_err, lpa::card::EuiccCard::kNoError);
  EXPECT_TRUE(lpa::data::ValidateGetRatResponseDer(got_rat));
  EXPECT_EQ(send_apdus_calls, 0);
}

TEST(RspSimulatorTest, SimulatedEuiccCardRetrieveNotificationChecksState) {
  lpa::util::AsyncWaiter miss_waiter;
  int miss_err = 0;
  lpa::util::AsyncWaiter hit_waiter;
  int hit_err = -1;
  uint64_t hit_seq = 0;

  {
    lpa::util::Looper exe;
    SimulatedEuiccCard card(&exe, /*log=*/nullptr);

    card.RetrieveNotification(
        42, &exe,
        [&miss_waiter, &miss_err](lpa::proto::NotificationMetadata&, int err) {
          miss_err = err;
          miss_waiter.Finish();
        });
    const bool miss_done = miss_waiter.Wait();
    if (!miss_done) {
      exe.Stop();
    }
    ASSERT_TRUE(miss_done);

    card.set_has_install_notif(true);
    card.RetrieveNotification(
        42, &exe,
        [&hit_waiter, &hit_err, &hit_seq](lpa::proto::NotificationMetadata& n,
                                          int err) {
          hit_err = err;
          hit_seq = n.seq_num();
          hit_waiter.Finish();
        });
    const bool hit_done = hit_waiter.Wait();
    exe.Stop();
    ASSERT_TRUE(hit_done);
  }

  EXPECT_NE(miss_err, lpa::card::EuiccCard::kNoError);
  EXPECT_EQ(hit_err, lpa::card::EuiccCard::kNoError);
  EXPECT_EQ(hit_seq, 42u);
}

TEST(RspSimulatorTest, SimulatedEuiccCardLoadBppSucceedsByDefault) {
  // Valid minimal 4-block BoundProfilePackage (0xBF36 -> 0xBF23, 0xA0, 0xA1,
  // 0xA3).
  constexpr int kTagBoundProfilePackage = 0xBF36;
  lpa::asn1::Asn1Node::Builder init_sc(lpa::tags::kTagInitialiseSecureChannel);
  init_sc.AddChildAsBytes(lpa::tags::kTagCtx0, {0x01, 0x02});
  lpa::asn1::Asn1Node::Builder seq87(lpa::tags::kTagCtxComp0);
  seq87.AddChildAsBytes(lpa::tags::kTagCtx7, {0x03});
  lpa::asn1::Asn1Node::Builder seq88(lpa::tags::kTagCtxComp1);
  seq88.AddChildAsBytes(lpa::tags::kTagCtx8, {0x04});
  lpa::asn1::Asn1Node::Builder seq86(lpa::tags::kTagCtxComp3);
  seq86.AddChildAsBytes(lpa::tags::kTagCtx6, {0x05});
  const std::vector<uint8_t> valid_bpp =
      lpa::asn1::Asn1Node::Builder(kTagBoundProfilePackage)
          .AddChild(&init_sc)
          .AddChild(&seq87)
          .AddChild(&seq88)
          .AddChild(&seq86)
          .BuildBytes();
  for (bool v25 : {false, true}) {
    lpa::util::AsyncWaiter waiter;
    int got_err = -1;
    std::vector<uint8_t> got_resp;
    {
      lpa::util::Looper exe;
      SimulatedEuiccCard card(&exe, /*log=*/nullptr);
      card.SetSgp22V25Enabled(v25);
      card.LoadBoundProfilePackage(
          valid_bpp, &exe,
          [&waiter, &got_err, &got_resp](std::vector<uint8_t>& resp, int err) {
            got_err = err;
            got_resp = resp;
            waiter.Finish();
          });
      const bool done = waiter.Wait();
      exe.Stop();
      ASSERT_TRUE(done) << "v25=" << v25;
    }
    EXPECT_EQ(got_err, lpa::card::EuiccCard::kNoError) << "v25=" << v25;
    auto node = lpa::asn1::DecodeFirstNodeFromBytes(got_resp, nullptr);
    ASSERT_NE(node, nullptr) << "v25=" << v25;
    EXPECT_TRUE(
        node->HasChild({lpa::tags::kTagProfileInstallationResultData,
                        lpa::tags::kTagCtxComp2, lpa::tags::kTagCtxComp0}))
        << "v25=" << v25;
  }
}

}  // namespace
}  // namespace hermes::tools
