// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef HERMES_TOOLS_LPA_VERIFY_LPA_FORMAT_H_
#define HERMES_TOOLS_LPA_VERIFY_LPA_FORMAT_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <google-lpa/lpa/core/ppr_policy.h>
#include <google-lpa/lpa/data/proto/euicc_spec_version.pb.h>
#include <google-lpa/lpa/data/proto/profile_info.pb.h>

namespace hermes::tools {

std::string BrilloErrorCode(int lpa_err);
std::string FormatLpaError(int err);
std::string FormatSpecVersion(const lpa::proto::EuiccSpecVersion& ver);
std::string FormatReleaseBytes(const std::vector<uint8_t>& bytes);
std::string ProfileClassToString(lpa::proto::ProfileClass cls);
std::string ProfileStateToString(lpa::proto::ProfileState state);
std::string RatResultToString(lpa::core::RatEvaluationResult result);
std::string FormatPprBits(uint32_t bits);
std::string FormatNotificationEvents(uint32_t mask);

void PrintProfileInfo(const lpa::proto::ProfileInfo& profile,
                      std::string_view prefix);

// Decodes and prints RulesAuthorisationTable (PPAR) entries from raw
// ES10b.GetRAT (0xBF43) DER bytes. Returns the number of decoded rules.
size_t DecodeAndPrintRat(const std::vector<uint8_t>& rat_bytes);

}  // namespace hermes::tools

#endif  // HERMES_TOOLS_LPA_VERIFY_LPA_FORMAT_H_
