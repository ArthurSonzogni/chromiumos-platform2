// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "hermes/tools/lpa_verify/lpa_format.h"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <base/location.h>
#include <base/strings/string_number_conversions.h>
#include <base/strings/stringprintf.h>
#include <google-lpa/lpa/asn1/asn1_decoder.h>
#include <google-lpa/lpa/asn1/asn1_node.h>
#include <google-lpa/lpa/core/lpa.h>
#include <google-lpa/lpa/data/constants.h>
#include <google-lpa/lpa/data/operator_id.h>
#include <google-lpa/lpa/data/proto/operator_id.pb.h>
#include <google-lpa/lpa/data/rat_der.h>

#include "hermes/lpa_util.h"

namespace hermes::tools {
namespace {

// ASN.1 tags for ES10b.GetRAT (GSMA SGP.22 v2.5 Section 5.7.22).
constexpr int kTagGetRatResponse = 0xBF43;
constexpr int kTagRatTable = 0xA0;
constexpr int kTagSequence = 0x30;
constexpr int kTagPprIds = 0x80;
constexpr int kTagAllowedOperators = 0xA1;
constexpr int kTagPprFlags = 0x82;

// Formats an OperatorId including explicit vs wildcard (present empty) GIDs per
// GSMA SGP.22 v2.5 Section 2.9.2.1.
std::string FormatOperatorId(const lpa::proto::OperatorId& op) {
  std::string desc = op.mcc() + op.mnc();
  if (op.has_gid1()) {
    desc +=
        op.gid1().empty() ? "/gid1:*" : "/gid1:" + base::HexEncode(op.gid1());
  }
  if (op.has_gid2()) {
    desc +=
        op.gid2().empty() ? "/gid2:*" : "/gid2:" + base::HexEncode(op.gid2());
  }
  return desc;
}

}  // namespace

std::string BrilloErrorCode(int lpa_err) {
  auto brillo_err = hermes::LpaErrorToBrillo(FROM_HERE, lpa_err);
  return brillo_err ? brillo_err->GetCode() : "<none>";
}

std::string FormatLpaError(int err) {
  if (err == lpa::core::Lpa::kNoError) {
    return "0 (kNoError)";
  }
  auto brillo_err = hermes::LpaErrorToBrillo(FROM_HERE, err);
  if (!brillo_err) {
    return base::StringPrintf("%d", err);
  }
  return base::StringPrintf("%d [%s: %s]", err, brillo_err->GetCode().c_str(),
                            brillo_err->GetMessage().c_str());
}

std::string FormatSpecVersion(const lpa::proto::EuiccSpecVersion& ver) {
  return base::StringPrintf("%d.%d.%d", ver.major(), ver.minor(),
                            ver.revision());
}

std::string FormatReleaseBytes(const std::vector<uint8_t>& bytes) {
  if (bytes.empty()) {
    return "<omitted>";
  }
  std::ostringstream oss;
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (i > 0) {
      oss << ".";
    }
    oss << static_cast<int>(bytes[i]);
  }
  return oss.str();
}

std::string ProfileClassToString(lpa::proto::ProfileClass cls) {
  switch (cls) {
    case lpa::proto::TESTING:
      return "TESTING";
    case lpa::proto::PROVISIONING:
      return "PROVISIONING";
    case lpa::proto::OPERATIONAL:
      return "OPERATIONAL";
  }
  return base::StringPrintf("UNKNOWN(%d)", static_cast<int>(cls));
}

std::string ProfileStateToString(lpa::proto::ProfileState state) {
  switch (state) {
    case lpa::proto::DISABLED:
      return "DISABLED";
    case lpa::proto::ENABLED:
      return "ENABLED";
  }
  return base::StringPrintf("UNKNOWN(%d)", static_cast<int>(state));
}

std::string RatResultToString(lpa::core::RatEvaluationResult result) {
  switch (result) {
    case lpa::core::RatEvaluationResult::kMalformedRat:
      return "kMalformedRat";
    case lpa::core::RatEvaluationResult::kNotAllowed:
      return "kNotAllowed";
    case lpa::core::RatEvaluationResult::kAllowedNoConsent:
      return "kAllowedNoConsent";
    case lpa::core::RatEvaluationResult::kAllowedConsentRequired:
      return "kAllowedConsentRequired";
  }
  return "kUnknown";
}

std::string FormatPprBits(uint32_t bits) {
  if (bits == 0) {
    return "none(0x0)";
  }
  std::vector<std::string> names;
  if (bits & lpa::data::policy_rule::kPprUpdateControl) {
    names.push_back("pprUpdateControl(0)");
  }
  if (bits & lpa::data::policy_rule::kDoNotDisable) {
    names.push_back("ppr1:doNotDisable(1)");
  }
  if (bits & lpa::data::policy_rule::kDoNotDelete) {
    names.push_back("ppr2:doNotDelete(2)");
  }
  if (bits & lpa::data::policy_rule::kDeleteAfterDisabling) {
    names.push_back("legacyPpr3:deleteAfterDisabling(3)");
  }
  const uint32_t known_mask = lpa::data::policy_rule::kPprUpdateControl |
                              lpa::data::policy_rule::kDoNotDisable |
                              lpa::data::policy_rule::kDoNotDelete |
                              lpa::data::policy_rule::kDeleteAfterDisabling;
  if (bits & ~known_mask) {
    names.push_back(base::StringPrintf("unknown(0x%x)", bits & ~known_mask));
  }
  std::ostringstream oss;
  for (size_t i = 0; i < names.size(); ++i) {
    if (i > 0) {
      oss << "|";
    }
    oss << names[i];
  }
  oss << base::StringPrintf(" (0x%x)", bits);
  return oss.str();
}

std::string FormatNotificationEvents(uint32_t mask) {
  std::vector<std::string> names;
  if (mask & lpa::data::notification_events::kEventInstall) {
    names.push_back("INSTALL");
  }
  if (mask & lpa::data::notification_events::kEventEnable) {
    names.push_back("ENABLE");
  }
  if (mask & lpa::data::notification_events::kEventDisable) {
    names.push_back("DISABLE");
  }
  if (mask & lpa::data::notification_events::kEventDelete) {
    names.push_back("DELETE");
  }
  constexpr uint32_t kKnownMask =
      lpa::data::notification_events::kEventInstall |
      lpa::data::notification_events::kEventEnable |
      lpa::data::notification_events::kEventDisable |
      lpa::data::notification_events::kEventDelete;
  if (mask & ~kKnownMask) {
    names.push_back(base::StringPrintf("UNKNOWN(0x%x)", mask & ~kKnownMask));
  }
  if (names.empty()) {
    return base::StringPrintf("0x%x", mask);
  }
  std::ostringstream oss;
  for (size_t i = 0; i < names.size(); ++i) {
    if (i > 0) {
      oss << "|";
    }
    oss << names[i];
  }
  return oss.str();
}

namespace {

bool IsValidRatPlmnField(const std::string& field,
                         size_t min_len,
                         size_t max_len) {
  if (field.size() < min_len || field.size() > max_len) {
    return false;
  }
  for (char c : field) {
    if ((c < '0' || c > '9') && c != 'E') {
      return false;
    }
  }
  return true;
}

}  // namespace

void PrintProfileInfo(const lpa::proto::ProfileInfo& profile,
                      std::string_view prefix) {
  std::string owner = "<none>";
  if (profile.has_profile_owner()) {
    owner = FormatOperatorId(profile.profile_owner());
  }
  const std::string state = profile.has_profile_state()
                                ? ProfileStateToString(profile.profile_state())
                                : "<omitted>";
  const std::string cls = profile.has_profile_class()
                              ? ProfileClassToString(profile.profile_class())
                              : "OPERATIONAL(default)";
  std::cout << prefix << "iccid=" << profile.iccid() << " state=" << state
            << " class=" << cls << " name=\"" << profile.profile_name() << "\""
            << " nick=\"" << profile.profile_nickname() << "\""
            << " spn=\"" << profile.service_provider_name() << "\""
            << " owner=" << owner
            << " ppr=" << FormatPprBits(profile.profile_policy_rules()) << "\n";
}

size_t DecodeAndPrintRat(const std::vector<uint8_t>& rat_bytes) {
  if (!lpa::data::ValidateGetRatResponseDer(rat_bytes)) {
    std::cout << "    (malformed 0xBF43 RAT DER; skipping decode)\n";
    return 0;
  }
  std::vector<uint8_t>::const_iterator start = rat_bytes.begin();
  std::unique_ptr<lpa::asn1::Asn1Node> root =
      lpa::asn1::DecodeFirstNodeFromBytes(rat_bytes, &start);
  if (!root || root->tag() != kTagGetRatResponse) {
    std::cout << "    (unable to decode outer 0xBF43 node)\n";
    return 0;
  }
  const lpa::asn1::Asn1Node* rat_node = root->GetChild(kTagRatTable);
  if (!rat_node) {
    std::cout << "    (no 0xA0 RulesAuthorisationTable node)\n";
    return 0;
  }
  std::vector<const lpa::asn1::Asn1Node*> rules =
      rat_node->GetChildren(kTagSequence);
  std::cout << "    Decoded RAT rules: " << rules.size() << "\n";
  for (size_t i = 0; i < rules.size(); ++i) {
    const lpa::asn1::Asn1Node* rule = rules[i];
    uint32_t ppr_ids = 0;
    bool ppr_high = false;
    bool ppr_ok = false;
    if (const auto* n = rule->GetChild(kTagPprIds)) {
      ppr_ok = n->TryAsBitString(&ppr_ids, &ppr_high);
    }
    std::string ppr_str;
    if (!ppr_ok) {
      ppr_str = "<malformed>";
    } else if ((ppr_ids & ~lpa::data::policy_rule::kPprUpdateControl) == 0 &&
               !ppr_high) {
      ppr_str = "<malformed:no-non-update-ppr>";
    } else if (ppr_ids == 0 && ppr_high) {
      ppr_str = "highBits-only";
    } else {
      ppr_str = FormatPprBits(ppr_ids) + (ppr_high ? " [+highBits]" : "");
    }
    uint32_t ppr_flags = 0;
    bool flags_ok = false;
    if (const auto* n = rule->GetChild(kTagPprFlags)) {
      flags_ok = n->TryAsBitString(&ppr_flags);
    }
    std::vector<std::string> ops;
    if (const auto* ops_node = rule->GetChild(kTagAllowedOperators)) {
      for (const auto* op_node : ops_node->GetChildren()) {
        lpa::proto::OperatorId op;
        if (op_node->tag() == kTagSequence &&
            lpa::data::operator_id::BuildOperatorId(op_node, &op) &&
            IsValidRatPlmnField(op.mcc(), 3, 3) &&
            IsValidRatPlmnField(op.mnc(), 2, 3)) {
          ops.push_back(FormatOperatorId(op));
        } else {
          ops.push_back("<invalid-op>");
        }
      }
    }
    std::ostringstream ops_str;
    for (size_t j = 0; j < ops.size(); ++j) {
      if (j > 0) {
        ops_str << ", ";
      }
      ops_str << ops[j];
    }
    std::cout << "    RAT[" << i << "]: pprIds=" << ppr_str
              << " consentRequired="
              << (flags_ok ? ((ppr_flags &
                               lpa::data::policy_rule::kFlagConsentRequired)
                                  ? "true"
                                  : "false")
                           : "<malformed>")
              << " operators=[" << ops_str.str() << "]\n";
  }
  return rules.size();
}

}  // namespace hermes::tools
