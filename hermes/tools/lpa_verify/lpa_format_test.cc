// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "hermes/tools/lpa_verify/lpa_format.h"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <google-lpa/lpa/asn1/asn1_converter.h>
#include <google-lpa/lpa/data/constants.h>
#include <gtest/gtest.h>

namespace hermes::tools {
namespace {

TEST(LpaVerifyFormatTest, FormatPprBits) {
  EXPECT_EQ(FormatPprBits(0), "none(0x0)");
  EXPECT_EQ(FormatPprBits(lpa::data::policy_rule::kDoNotDisable |
                          lpa::data::policy_rule::kDoNotDelete),
            "ppr1:doNotDisable(1)|ppr2:doNotDelete(2) (0x6)");
  EXPECT_EQ(FormatPprBits(lpa::data::policy_rule::kPprUpdateControl | 0x80),
            "pprUpdateControl(0)|unknown(0x80) (0x81)");
}

TEST(LpaVerifyFormatTest, FormatNotificationEventsPreservesUnknownBits) {
  EXPECT_EQ(FormatNotificationEvents(0), "0x0");
  EXPECT_EQ(
      FormatNotificationEvents(lpa::data::notification_events::kEventInstall |
                               lpa::data::notification_events::kEventDelete),
      "INSTALL|DELETE");
  EXPECT_EQ(FormatNotificationEvents(
                lpa::data::notification_events::kEventInstall | 0x100),
            "INSTALL|UNKNOWN(0x100)");
  EXPECT_EQ(FormatNotificationEvents(0x200), "UNKNOWN(0x200)");
}

TEST(LpaVerifyFormatTest, DecodeAndPrintRatRejectsMalformedDerSafely) {
  // Truncated multi-byte tag and 4-byte negative-length DER must return 0
  // without invoking DecodeFirstNodeFromBytes on invalid input.
  EXPECT_EQ(DecodeAndPrintRat({}), 0u);
  EXPECT_EQ(DecodeAndPrintRat({0xBF}), 0u);
  EXPECT_EQ(
      DecodeAndPrintRat({0xBF, 0x43, 0x84, 0xFF, 0xFF, 0xFF, 0xFD, 0xA0, 0x00}),
      0u);
}

TEST(LpaVerifyFormatTest, DecodeAndPrintRatDistinguishesWildcardAndOmittedGid) {
  // SGP.23 default RAT rule with wildcard gid1 (81 00) and gid2 (82 00).
  const std::vector<uint8_t> wildcard_rat = lpa::asn1::HexToBytes(
      "BF4319A017301580020560A10B30098003EEEEEE8100820082020780");
  std::ostringstream captured;
  std::streambuf* old_buf = std::cout.rdbuf(captured.rdbuf());
  const size_t rules = DecodeAndPrintRat(wildcard_rat);
  std::cout.rdbuf(old_buf);

  EXPECT_EQ(rules, 1u);
  EXPECT_NE(captured.str().find("/gid1:*/gid2:*"), std::string::npos)
      << captured.str();

  // Rule with omitted gid1/gid2 must NOT print wildcard markers.
  const std::vector<uint8_t> omitted_gid_rat =
      lpa::asn1::HexToBytes("BF4315A013301180020560A10730058003EEEEEE82020780");
  captured.str("");
  captured.clear();
  old_buf = std::cout.rdbuf(captured.rdbuf());
  const size_t rules_omitted = DecodeAndPrintRat(omitted_gid_rat);
  std::cout.rdbuf(old_buf);

  EXPECT_EQ(rules_omitted, 1u);
  EXPECT_EQ(captured.str().find("/gid1:"), std::string::npos) << captured.str();
  EXPECT_EQ(captured.str().find("/gid2:"), std::string::npos) << captured.str();
}

TEST(LpaVerifyFormatTest, PrintProfileInfoHandlesOmittedClassAndState) {
  lpa::proto::ProfileInfo profile;
  profile.set_iccid("89012345678901234567");
  profile.set_profile_name("Carrier");
  std::ostringstream captured;
  std::streambuf* old_buf = std::cout.rdbuf(captured.rdbuf());
  PrintProfileInfo(profile, "  ");
  std::cout.rdbuf(old_buf);

  EXPECT_NE(captured.str().find("state=<omitted>"), std::string::npos)
      << captured.str();
  EXPECT_NE(captured.str().find("class=OPERATIONAL(default)"),
            std::string::npos)
      << captured.str();
}

TEST(LpaVerifyFormatTest, DecodeAndPrintRatFlagsMalformedPparSemantics) {
  // Rule with pprUpdateControl-only (0x80) and invalid PLMN nibble (0xAA) plus
  // non-SEQUENCE child (0x04 0x00) in allowedOperators.
  const std::vector<uint8_t> bad_ppr_rat = lpa::asn1::HexToBytes(
      "BF4317A015301380020780A10930058003AAAAAA040082020780");
  std::ostringstream captured;
  std::streambuf* old_buf = std::cout.rdbuf(captured.rdbuf());
  EXPECT_EQ(DecodeAndPrintRat(bad_ppr_rat), 1u);
  std::cout.rdbuf(old_buf);
  EXPECT_NE(captured.str().find("pprIds=<malformed:no-non-update-ppr>"),
            std::string::npos)
      << captured.str();
  EXPECT_NE(captured.str().find("operators=[<invalid-op>, <invalid-op>]"),
            std::string::npos)
      << captured.str();

  // Rule with only a high bit set (bit 32 -> 5 bytes: 00 00 00 00 80).
  const std::vector<uint8_t> high_bit_rat = lpa::asn1::HexToBytes(
      "BF4319A01730158006070000000080A10730058003EEEEEE82020780");
  captured.str("");
  captured.clear();
  old_buf = std::cout.rdbuf(captured.rdbuf());
  EXPECT_EQ(DecodeAndPrintRat(high_bit_rat), 1u);
  std::cout.rdbuf(old_buf);
  EXPECT_NE(captured.str().find("pprIds=highBits-only"), std::string::npos)
      << captured.str();
}

}  // namespace
}  // namespace hermes::tools
