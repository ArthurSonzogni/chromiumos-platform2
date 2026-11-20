// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <sysexits.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

#include <base/logging.h>
#include <brillo/flag_helper.h>
#include <brillo/syslog_logging.h>

#include "hermes/tools/lpa_verify/daemon.h"
#include "hermes/tools/lpa_verify/types.h"

namespace {

void ScrubSensitiveArgv(int argc, char** argv) {
  static constexpr const char* kSensitiveFlags[] = {
      "activation_code",
      "duplicate_activation_code",
      "confirmation_code",
      "smds_ac",
  };
  for (int i = 1; i < argc; ++i) {
    if (!argv[i] || argv[i][0] != '-') {
      continue;
    }
    // brillo::FlagHelper accepts --flag=value, -flag=value, --flag value, and
    // -flag value.
    char* name = argv[i] + 1;
    if (*name == '-') {
      ++name;
      if (*name == '\0') {
        break;  // End-of-flags "--" marker.
      }
    }
    for (const char* flag : kSensitiveFlags) {
      const size_t flag_len = std::strlen(flag);
      if (std::strncmp(name, flag, flag_len) != 0) {
        continue;
      }
      if (name[flag_len] == '=') {
        char* val = name + flag_len + 1;
        std::memset(val, '*', std::strlen(val));
        break;
      }
      if (name[flag_len] == '\0') {
        if (i + 1 < argc && argv[i + 1]) {
          std::memset(argv[i + 1], '*', std::strlen(argv[i + 1]));
          ++i;
        }
        break;
      }
    }
  }
}

std::string FlagOrEnv(const std::string& flag_val, const char* env_name) {
  if (!flag_val.empty()) {
    return flag_val;
  }
  const char* env_val = std::getenv(env_name);
  return env_val ? std::string(env_val) : std::string();
}

}  // namespace

int main(int argc, char** argv) {
  DEFINE_string(
      mode, "safe",
      "Test mode: safe (default; read-only euicc+stress+error_checks), init "
      "(standalone modem/slot discovery), euicc, stress, error_checks, toggle, "
      "get_metadata, smds, lifecycle, confirmation_code, ppr, "
      "reset_test_profiles, delete, all (requires --activation_code)");
  DEFINE_bool(enable_sgp22_v25, false,
              "Enable GSMA SGP.22 v2.5 behavior in google-lpa and hermes");
  DEFINE_bool(compare_modes, false,
              "Run the selected mode twice: legacy (false) then v2.5 (true) "
              "and print a side-by-side comparison");
  DEFINE_int32(slot, -1,
               "Physical eUICC slot (1-based) to target; -1 auto-selects "
               "first discovered eUICC");
  DEFINE_bool(test_mode, true, "Enable LPA test mode (SetTestMode)");
  DEFINE_bool(test_certs, true,
              "Use GSMA test CA certificates (/usr/share/hermes-ca-certificates"
              "/test/) instead of prod/");
  DEFINE_string(activation_code, "",
                "Activation code (1$<smdp>$<matching_id>...) for lifecycle, "
                "confirmation_code, ppr, or get_metadata");
  DEFINE_string(
      duplicate_activation_code, "",
      "Optional second AC with the same ICCID for "
      "--test_duplicate_install=true (defaults to --activation_code)");
  DEFINE_string(confirmation_code, "",
                "Valid confirmation code for confirmation_code/lifecycle/ppr");
  DEFINE_string(smds_ac, "",
                "SM-DS activation code override (defaults to GSMA test/prod "
                "root SM-DS matching --test_certs)");
  DEFINE_string(iccid, "", "Target ICCID for --mode=delete");
  DEFINE_bool(allow_policy_rules, false,
              "Value of DownloadOptions.allow_policy_rules");
  DEFINE_bool(retry_with_allow_policy_rules, false,
              "In --mode=ppr, retry with allow_policy_rules=true if initial "
              "attempt rejects with kPprNotSupported");
  DEFINE_bool(accept_euicc_ppr_error, false,
              "In --mode=ppr with SGP.22 v2.5 enabled, accept physical eUICC "
              "LoadBoundProfilePackage ErrorReason=15 (pprNotAllowed) when "
              "verifying standalone pprUpdateControl(0) passthrough");
  DEFINE_bool(test_wrong_cc, true,
              "In --mode=confirmation_code, send a wrong confirmation code "
              "before the valid one");
  DEFINE_bool(test_non_test_mode_abort, false,
              "In --mode=lifecycle, first test aborting a test profile with "
              "SetTestMode(false)");
  DEFINE_bool(test_bad_matching_id, false,
              "In --mode=lifecycle, first test an invalid matching ID against "
              "the SM-DP+ host and verify clean transaction reset");
  DEFINE_bool(
      test_duplicate_install, false,
      "In --mode=lifecycle, attempt a duplicate install while the "
      "profile is installed to exercise BPP errorResult / non-collision");
  DEFINE_bool(flush_notifications, false,
              "In --mode=euicc/safe, also execute Lpa::SendNotifications()");
  DEFINE_bool(allow_destructive, false,
              "Safety guard required to DeleteProfile or ResetMemory");
  DEFINE_bool(allow_operational_delete, false,
              "Explicit override required by --mode=delete to delete an "
              "OPERATIONAL carrier profile");
  DEFINE_bool(cleanup_after_install, true,
              "Delete newly installed profile at end of lifecycle/"
              "confirmation_code/ppr (also requires --allow_destructive=true)");
  DEFINE_bool(allow_concurrent_hermes, false,
              "Allow running while org.chromium.Hermes is running (unsafe on "
              "MBIM modems)");
  DEFINE_int32(init_timeout_sec, 45,
               "Timeout in seconds waiting for modem/eSIM initialization");
  DEFINE_int32(log_level, 0,
               "Logging level (0=INFO, 1=WARNING, -1=VLOG1, -2=VLOG2)");

  brillo::FlagHelper::Init(
      argc, argv, "On-DUT Hermes + google-lpa real-modem verification harness");
  ScrubSensitiveArgv(argc, argv);
  brillo::InitLog(brillo::kLogToStderr);
  logging::SetMinLogLevel(FLAGS_log_level);

  if (FLAGS_init_timeout_sec <= 0) {
    LOG(ERROR) << "Invalid --init_timeout_sec=" << FLAGS_init_timeout_sec
               << " (must be > 0)";
    return EX_USAGE;
  }
  if (FLAGS_slot != -1 &&
      (FLAGS_slot < 1 || FLAGS_slot > std::numeric_limits<uint8_t>::max())) {
    LOG(ERROR) << "Invalid --slot=" << FLAGS_slot
               << " (must be -1 for auto-select or 1..255)";
    return EX_USAGE;
  }
  if (!hermes::tools::LpaVerifyDaemon::IsSupportedMode(FLAGS_mode)) {
    LOG(ERROR) << "Unsupported --mode=" << FLAGS_mode;
    return EX_USAGE;
  }

  hermes::tools::VerifierConfig cfg;
  cfg.mode = FLAGS_mode;
  cfg.enable_sgp22_v25 = FLAGS_enable_sgp22_v25;
  cfg.compare_modes = FLAGS_compare_modes;
  cfg.slot = FLAGS_slot;
  cfg.test_mode = FLAGS_test_mode;
  cfg.test_certs = FLAGS_test_certs;
  cfg.activation_code =
      FlagOrEnv(FLAGS_activation_code, "HERMES_LPA_VERIFY_ACTIVATION_CODE");
  cfg.duplicate_activation_code =
      FlagOrEnv(FLAGS_duplicate_activation_code,
                "HERMES_LPA_VERIFY_DUPLICATE_ACTIVATION_CODE");
  cfg.confirmation_code =
      FlagOrEnv(FLAGS_confirmation_code, "HERMES_LPA_VERIFY_CONFIRMATION_CODE");
  cfg.smds_ac = FlagOrEnv(FLAGS_smds_ac, "HERMES_LPA_VERIFY_SMDS_AC");
  cfg.iccid = FLAGS_iccid;
  cfg.allow_policy_rules = FLAGS_allow_policy_rules;
  cfg.retry_with_allow_policy_rules = FLAGS_retry_with_allow_policy_rules;
  cfg.accept_euicc_ppr_error = FLAGS_accept_euicc_ppr_error;
  cfg.test_wrong_cc = FLAGS_test_wrong_cc;
  cfg.test_non_test_mode_abort = FLAGS_test_non_test_mode_abort;
  cfg.test_bad_matching_id = FLAGS_test_bad_matching_id;
  cfg.test_duplicate_install = FLAGS_test_duplicate_install;
  cfg.flush_notifications = FLAGS_flush_notifications;
  cfg.allow_destructive = FLAGS_allow_destructive;
  cfg.allow_operational_delete = FLAGS_allow_operational_delete;
  cfg.cleanup_after_install = FLAGS_cleanup_after_install;
  cfg.allow_concurrent_hermes = FLAGS_allow_concurrent_hermes;
  cfg.init_timeout_sec = FLAGS_init_timeout_sec;

  hermes::tools::LpaVerifyDaemon daemon(std::move(cfg));
  return daemon.Run();
}
