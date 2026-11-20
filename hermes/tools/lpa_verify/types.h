// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef HERMES_TOOLS_LPA_VERIFY_TYPES_H_
#define HERMES_TOOLS_LPA_VERIFY_TYPES_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <base/functional/callback.h>

namespace hermes::tools {

struct VerifierConfig {
  std::string mode;
  bool enable_sgp22_v25 = false;
  bool compare_modes = false;
  int32_t slot = -1;
  bool test_mode = true;
  bool test_certs = true;
  std::string activation_code;
  std::string duplicate_activation_code;
  std::string confirmation_code;
  std::string smds_ac;
  std::string iccid;
  bool allow_policy_rules = false;
  bool retry_with_allow_policy_rules = false;
  bool accept_euicc_ppr_error = false;
  bool test_wrong_cc = true;
  bool test_non_test_mode_abort = false;
  bool test_bad_matching_id = false;
  bool test_duplicate_install = false;
  bool flush_notifications = false;
  bool allow_destructive = false;
  bool allow_operational_delete = false;
  bool cleanup_after_install = true;
  bool allow_concurrent_hermes = false;
  int32_t init_timeout_sec = 45;
};

enum class StepStatus {
  kPass,
  kFail,
  kSkip,
};

struct StepResult {
  std::string name;
  StepStatus status = StepStatus::kPass;
  int64_t elapsed_ms = 0;
  std::string expected;
  std::string actual;
  std::string reason;
};

struct PassSnapshot {
  bool sgp22_v25_enabled = false;
  std::string initial_spec_version;
  std::string eid;
  std::string euicc_info1_spec_version;
  std::string utran_rel;
  std::string eutran_rel;
  std::string nr_epc_rel;
  std::string nr_5gc_rel;
  std::string eutran_5gc_rel;
  std::string expected_admin_protocol;
  bool profiles_ok = false;
  std::vector<std::string> installed_iccids;
  bool rat_ok = false;
  bool rat_der_valid = false;
  size_t rat_raw_bytes = 0;
  size_t rat_rule_count = 0;
  std::vector<StepResult> steps;

  int PassCount() const {
    return static_cast<int>(std::count_if(
        steps.begin(), steps.end(),
        [](const StepResult& r) { return r.status == StepStatus::kPass; }));
  }

  int FailCount() const {
    return static_cast<int>(std::count_if(
        steps.begin(), steps.end(),
        [](const StepResult& r) { return r.status == StepStatus::kFail; }));
  }

  int SkipCount() const {
    return static_cast<int>(std::count_if(
        steps.begin(), steps.end(),
        [](const StepResult& r) { return r.status == StepStatus::kSkip; }));
  }
};

// Copyable wrapper around a one-shot base::OnceClosure so it can be captured
// inside std::function callbacks used by google-lpa.
class SharedClosure {
 public:
  explicit SharedClosure(base::OnceClosure cb)
      : cb_(std::make_shared<base::OnceClosure>(std::move(cb))) {}

  void Run() const {
    if (cb_ && *cb_) {
      std::move(*cb_).Run();
    }
  }

 private:
  std::shared_ptr<base::OnceClosure> cb_;
};

// Callback interface used by sub-modules to record structured check outcomes.
class ResultRecorder {
 public:
  virtual ~ResultRecorder() = default;

  virtual void RecordCheck(const std::string& name,
                           bool passed,
                           int64_t elapsed_ms,
                           const std::string& expected,
                           const std::string& actual,
                           const std::string& reason) = 0;
  virtual void RecordSkip(const std::string& name,
                          const std::string& reason) = 0;
};

}  // namespace hermes::tools

#endif  // HERMES_TOOLS_LPA_VERIFY_TYPES_H_
