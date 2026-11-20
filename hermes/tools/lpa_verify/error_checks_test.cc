// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "hermes/tools/lpa_verify/error_checks_sim.h"
#include "hermes/tools/lpa_verify/types.h"

namespace hermes::tools {
namespace {

class TestRecorder : public ResultRecorder {
 public:
  void RecordCheck(const std::string& name,
                   bool passed,
                   int64_t elapsed_ms,
                   const std::string& expected,
                   const std::string& actual,
                   const std::string& reason) override {
    results_.push_back(
        StepResult{name, passed ? StepStatus::kPass : StepStatus::kFail,
                   elapsed_ms, expected, actual, reason});
  }

  void RecordSkip(const std::string& name, const std::string& reason) override {
    results_.push_back(StepResult{name, StepStatus::kSkip, 0, "", "", reason});
  }

  const std::vector<StepResult>& results() const { return results_; }

 private:
  std::vector<StepResult> results_;
};

void ExpectAllPassed(const std::vector<StepResult>& results, bool v25) {
  ASSERT_FALSE(results.empty());
  for (const auto& r : results) {
    EXPECT_EQ(r.status, StepStatus::kPass)
        << "v25=" << v25 << " check=" << r.name << " expected=[" << r.expected
        << "] actual=[" << r.actual << "] reason=" << r.reason;
  }
}

TEST(LpaVerifyErrorChecksTest, SmdpAndParserChecksPassInBothModes) {
  for (bool v25 : {false, true}) {
    ExpectAllPassed(RunSmdpAndParserErrorChecks(v25), v25);
  }
}

TEST(LpaVerifyErrorChecksTest, BppErrorAndCancelChecksPassInBothModes) {
  for (bool v25 : {false, true}) {
    ExpectAllPassed(RunBppErrorAndCancelChecks(v25, "/tmp/unused_certs/"), v25);
  }
}

TEST(LpaVerifyErrorChecksTest, LpaErrorToBrilloChecksPass) {
  TestRecorder recorder;
  RunLpaErrorToBrilloChecks(&recorder);
  ExpectAllPassed(recorder.results(), /*v25=*/true);
}

}  // namespace
}  // namespace hermes::tools
