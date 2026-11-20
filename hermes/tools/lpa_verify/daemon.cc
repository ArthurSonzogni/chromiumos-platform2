// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "hermes/tools/lpa_verify/daemon.h"

#include <sysexits.h>

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <base/check.h>
#include <base/functional/bind.h>
#include <base/functional/callback.h>
#include <base/logging.h>
#include <base/strings/stringprintf.h>
#include <base/task/single_thread_task_runner.h>
#include <base/time/time.h>
#include <chromeos/dbus/service_constants.h>
#include <glib-bridge/glib_bridge.h>
#include <glib-bridge/glib_logger.h>
#include <google-lpa/lpa/card/euicc_card.h>
#include <google-lpa/lpa/core/lpa.h>

#include "hermes/hermes_common.h"
#include "hermes/tools/lpa_verify/lpa_format.h"
#include "hermes/tools/lpa_verify/report.h"
#include "hermes/tools/lpa_verify/rsp_simulator.h"
#if USE_QRTR
#include "hermes/modem_qrtr.h"
#include "hermes/socket_qrtr.h"
#else
#include "hermes/libmbim_impl.h"
#include "hermes/modem_mbim.h"
#endif

namespace hermes::tools {
namespace {

constexpr char kCertsBaseDir[] = "/usr/share/hermes-ca-certificates/";
constexpr base::TimeDelta kComparePassCooldown = base::Seconds(3);

}  // namespace

void SlotTracker::OnEuiccUpdated(uint8_t physical_slot,
                                 hermes::EuiccSlotInfo slot_info) {
  LOG(INFO) << "Discovered eUICC physical_slot="
            << static_cast<int>(physical_slot) << " eid=" << slot_info.eid()
            << " active=" << slot_info.IsActive();
  slots_.insert_or_assign(physical_slot, std::move(slot_info));
}

void SlotTracker::OnEuiccRemoved(uint8_t physical_slot) {
  LOG(WARNING) << "eUICC removed physical_slot="
               << static_cast<int>(physical_slot);
  slots_.erase(physical_slot);
}

void SlotTracker::OnLogicalSlotUpdated(uint8_t physical_slot,
                                       std::optional<uint8_t> logical_slot) {
  auto it = slots_.find(physical_slot);
  if (it != slots_.end()) {
    it->second.SetLogicalSlot(logical_slot);
  }
}

LpaVerifyDaemon::LpaVerifyDaemon(VerifierConfig config)
    : config_(std::move(config)), weak_factory_(this) {}

LpaVerifyDaemon::~LpaVerifyDaemon() = default;

bool LpaVerifyDaemon::IsSupportedMode(const std::string& mode) {
  return mode == "init" || mode == "safe" || mode == "euicc" ||
         mode == "stress" || mode == "error_checks" || mode == "toggle" ||
         mode == "get_metadata" || mode == "smds" || mode == "lifecycle" ||
         mode == "confirmation_code" || mode == "ppr" ||
         mode == "reset_test_profiles" || mode == "delete" || mode == "all";
}

int LpaVerifyDaemon::OnInit() {
  const int rc = brillo::DBusDaemon::OnInit();
  if (rc != EX_OK) {
    return rc;
  }
  glib_bridge_ = std::make_unique<glib_bridge::GlibBridge>();
  glib_bridge::ForwardLogs();
  executor_ = std::make_unique<hermes::Executor>(
      base::SingleThreadTaskRunner::GetCurrentDefault());
  smdp_factory_ =
      std::make_unique<hermes::SmdpFactory>(&logger_, executor_.get());
  smds_factory_ = std::make_unique<hermes::SmdsFactory>();
  return EX_OK;
}

int LpaVerifyDaemon::OnEventLoopStarted() {
  const int rc = brillo::DBusDaemon::OnEventLoopStarted();
  if (rc != EX_OK) {
    return rc;
  }

  if (!config_.allow_concurrent_hermes) {
    const std::string owner = bus_->GetServiceOwnerAndBlock(
        hermes::kHermesServiceName, dbus::Bus::SUPPRESS_ERRORS);
    if (!owner.empty()) {
      LOG(ERROR) << hermes::kHermesServiceName
                 << " is currently running (owner=" << owner
                 << "). Run `stop hermes` before running hermes_lpa_verify "
                    "(and `start hermes` afterwards), or pass "
                    "--allow_concurrent_hermes=true to override.";
      return EX_UNAVAILABLE;
    }
  }

  if (config_.compare_modes) {
    if (config_.mode == "delete" || config_.mode == "reset_test_profiles" ||
        config_.mode == "get_metadata" || config_.mode == "lifecycle" ||
        config_.mode == "confirmation_code" || config_.mode == "ppr" ||
        config_.mode == "all") {
      LOG(ERROR) << "--compare_modes=true is not supported with --mode="
                 << config_.mode
                 << " because Pass 1 consumes/mutates single-use orders or "
                    "target profiles before Pass 2.";
      return EX_USAGE;
    }
    pass_queue_ = {false, true};
  } else {
    pass_queue_ = {config_.enable_sgp22_v25};
  }

  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&LpaVerifyDaemon::StartNextPass,
                                weak_factory_.GetWeakPtr()));
  return EX_OK;
}

void LpaVerifyDaemon::OnShutdown(int* exit_code) {
  // Invalidate weak pointers before tearing down members so brillo::Daemon's
  // post-OnShutdown message-loop drain drops any queued callbacks safely.
  weak_factory_.InvalidateWeakPtrs();
  if (error_check_thread_) {
    error_check_thread_->Stop();
    error_check_thread_.reset();
  }
  TeardownCurrentPass();
  smds_factory_.reset();
  smdp_factory_.reset();
  executor_.reset();
  glib_bridge_.reset();
  brillo::DBusDaemon::OnShutdown(exit_code);
  if (*exit_code == EX_OK && !pass_queue_.empty()) {
    bool any_pass_failed = false;
    for (const auto& pass : completed_passes_) {
      if (pass.FailCount() > 0) {
        any_pass_failed = true;
        break;
      }
    }
    if (!all_passes_completed_ || any_pass_failed) {
      *exit_code = 1;
    }
  }
}

std::string LpaVerifyDaemon::TlsCertsDir() const {
  return std::string(kCertsBaseDir) + (config_.test_certs ? "test/" : "prod/");
}

std::unique_ptr<lpa::core::Lpa> LpaVerifyDaemon::BuildLpaInstance(
    lpa::card::EuiccCard* card,
    lpa::smdp::SmdpClientFactory* smdp_factory,
    bool v25) {
  lpa::core::Lpa::Builder builder;
  builder.SetEuiccCard(card)
      .SetSmdpClientFactory(smdp_factory)
      .SetSmdsClientFactory(smds_factory_.get())
      .SetLogger(&logger_)
      .SetAutoSendNotifications(false)
      .SetSgp22V25Enabled(v25);
  auto lpa = builder.Build();
  lpa->SetTlsCertsDir(TlsCertsDir());
  return lpa;
}

void LpaVerifyDaemon::TeardownCurrentPass() {
  // Invalidate pass-scoped callbacks before destroying pass state so stale
  // callbacks from Pass 1 cannot leak into Pass 2 or touch cleared members.
  weak_factory_.InvalidateWeakPtrs();
  init_timeout_gen_++;
  ResetAuxSimulator();
  if (lpa_) {
    lpa_.reset();
  }
  mm_proxy_raw_ = nullptr;
  modem_.reset();
  slot_tracker_.Clear();
  selected_slot_.reset();
  initial_slot_active_ = true;
}

void LpaVerifyDaemon::ResetAuxSimulator() {
  // Stop auxiliary simulator executor before destroying aux_lpa_ and
  // aux_smdp_factory_ so no in-flight SendHttps task holds dangling pointers.
  if (aux_smdp_exe_) {
    aux_smdp_exe_->Stop();
  }
  aux_lpa_.reset();
  aux_smdp_factory_.reset();
  aux_smdp_exe_.reset();
}

void LpaVerifyDaemon::StartNextPass() {
  if (pass_index_ >= pass_queue_.size()) {
    PrintFinalSummary(completed_passes_);
    bool any_fail = false;
    for (const auto& snap : completed_passes_) {
      if (snap.FailCount() > 0) {
        any_fail = true;
      }
    }
    all_passes_completed_ = true;
    QuitWithExitCode(any_fail ? 1 : EX_OK);
    return;
  }

  const bool v25 = pass_queue_[pass_index_];
  current_pass_ = PassSnapshot();
  current_pass_.sgp22_v25_enabled = v25;
  current_pass_.expected_admin_protocol =
      v25 ? hermes::kSgp22AdminProtocolVersion
          : hermes::kLegacyAdminProtocolVersion;
  steps_.clear();
  step_index_ = 0;
  last_rat_bytes_.clear();
  installed_iccid_.clear();
  installed_ppr_rules_ = 0;
  lifecycle_orig_enabled_iccid_.clear();
  lifecycle_orig_blocks_disable_ = false;
  ppr_rejected_without_consent_ = false;

  std::cout << "\n============================================================="
               "===================\n";
  std::cout << "PASS " << (pass_index_ + 1) << "/" << pass_queue_.size()
            << " | mode=" << config_.mode
            << " | sgp22_v25=" << (v25 ? "ENABLED (true)" : "LEGACY (false)")
            << " | test_mode=" << (config_.test_mode ? "true" : "false")
            << " | test_certs=" << (config_.test_certs ? "true" : "false")
            << "\n";
  std::cout << "==============================================================="
               "=================\n"
            << std::flush;

  auto mm_proxy = std::make_unique<hermes::ModemManagerProxy>(bus_, v25);
  mm_proxy_raw_ = mm_proxy.get();
#if USE_QRTR
  modem_ = hermes::ModemQrtr::Create(std::make_unique<hermes::SocketQrtr>(),
                                     &logger_, executor_.get(),
                                     std::move(mm_proxy), v25);
#else
  modem_ = hermes::ModemMbim::Create(&logger_, executor_.get(),
                                     std::make_unique<hermes::LibmbimImpl>(),
                                     std::move(mm_proxy), v25);
#endif
  if (!modem_) {
    mm_proxy_raw_ = nullptr;
    RecordCheck("ModemCreate", false, 0, "non-null modem instance", "nullptr",
                "Modem creation failed (QRTR/MBIM unavailable or lacking "
                "permissions)");
    FinishCurrentPass();
    return;
  }

  // Verify initial fallback spec_version BEFORE GetEuiccInfo1 overrides it via
  // SetCardVersion(). Derive expectations directly from hermes_common.h
  // constants (2.5.0 for v2.5 vs 2.2.0 legacy fallback across all modems).
  const std::string init_ver = FormatSpecVersion(modem_->GetCardVersion());
  const std::string expected_init_ver =
      v25 ? base::StringPrintf("%d.%d.%d", hermes::kSgp22SpecMajor,
                               hermes::kSgp22SpecMinor,
                               hermes::kSgp22SpecRevision)
          : base::StringPrintf("%d.%d.%d", hermes::kLegacySgp22SpecMajor,
                               hermes::kLegacySgp22SpecMinor,
                               hermes::kLegacySgp22SpecRevision);
  current_pass_.initial_spec_version = init_ver;
  RecordCheck("InitialSpecVersion(pre-GetEuiccInfo1)",
              init_ver == expected_init_ver, 0, expected_init_ver, init_ver,
              "Modem fallback SGP.22 spec version before ES10b.GetEuiccInfo1");

  lpa_ = BuildLpaInstance(modem_.get(), smdp_factory_.get(), v25);

  const bool lpa_flag = lpa_->sgp22_v25_enabled();
  const bool card_flag =
      static_cast<lpa::card::EuiccCard*>(modem_.get())->sgp22_v25_enabled();
  RecordCheck(
      "FlagPropagation(Lpa+EuiccCard)", lpa_flag == v25 && card_flag == v25, 0,
      base::StringPrintf("Lpa=%d EuiccCard=%d", v25, v25),
      base::StringPrintf("Lpa=%d EuiccCard=%d", lpa_flag, card_flag),
      "Lpa::Builder::SetSgp22V25Enabled propagation to Lpa and EuiccCard");

  init_start_ = base::TimeTicks::Now();
  const uint64_t gen = ++init_timeout_gen_;
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(
      FROM_HERE,
      base::BindOnce(&LpaVerifyDaemon::OnInitTimeout,
                     weak_factory_.GetWeakPtr(), gen),
      base::Seconds(config_.init_timeout_sec));

  modem_->Initialize(&slot_tracker_,
                     base::BindOnce(&LpaVerifyDaemon::OnModemInitialized,
                                    weak_factory_.GetWeakPtr(), gen));
}

void LpaVerifyDaemon::OnInitTimeout(uint64_t gen) {
  if (gen != init_timeout_gen_) {
    return;
  }
  init_timeout_gen_++;
  RecordCheck("ModemInitialize", false,
              (base::TimeTicks::Now() - init_start_).InMilliseconds(),
              "modem ready with >=1 eUICC slot",
              base::StringPrintf("timeout after %ds", config_.init_timeout_sec),
              "Timed out waiting for ModemManager / eUICC slot discovery");
#if !USE_QRTR
  // ModemMbim issues uncancellable libmbim async calls capturing raw `this`.
  // Stop GLib dispatch immediately (before FinishCurrentPass() posts
  // TeardownCurrentPass() and frees ModemMbim ahead of OnShutdown()) and abort
  // any remaining compare passes so stale libmbim callbacks can never fire.
  glib_bridge_.reset();
  if (pass_index_ + 1 < pass_queue_.size()) {
    LOG(WARNING) << "Aborting remaining --compare_modes passes after MBIM "
                    "init timeout to prevent stale libmbim callbacks";
    pass_queue_.resize(pass_index_ + 1);
  }
#endif
  FinishCurrentPass();
}

void LpaVerifyDaemon::OnModemInitialized(uint64_t gen, int err) {
  if (gen != init_timeout_gen_) {
    return;
  }
  const uint64_t next_gen = ++init_timeout_gen_;
  const int64_t ms = (base::TimeTicks::Now() - init_start_).InMilliseconds();
  if (err != hermes::kSuccess) {
    RecordCheck(
        "ModemInitialize", false, ms, "kSuccess (0)",
        base::StringPrintf("err=%d (%s)", err, hermes::GetDBusError(err)),
        "ModemMbim/ModemQrtr Initialize() failed");
    FinishCurrentPass();
    return;
  }
  // ModemMbim invokes cb before OnEuiccUpdated(); post continuation so
  // SlotTracker has received all discovered eUICC slots.
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&LpaVerifyDaemon::OnSlotsReady,
                                weak_factory_.GetWeakPtr(), next_gen, ms));
}

void LpaVerifyDaemon::OnSlotsReady(uint64_t gen, int64_t init_ms) {
  if (gen != init_timeout_gen_) {
    return;
  }
  if (slot_tracker_.slots().empty()) {
    RecordCheck("ModemInitialize", false, init_ms, ">=1 eUICC slot",
                "0 slots discovered", "No eUICC slot reported by modem");
    FinishCurrentPass();
    return;
  }

  if (config_.slot != -1) {
    if (config_.slot < 1 ||
        config_.slot > std::numeric_limits<uint8_t>::max()) {
      RecordCheck("ModemInitialize", false, init_ms,
                  "slot in [1..255] or -1 (auto)",
                  base::StringPrintf("slot=%d", config_.slot),
                  "Requested --slot out of [1..255] range");
      FinishCurrentPass();
      return;
    }
    auto it = slot_tracker_.slots().find(static_cast<uint8_t>(config_.slot));
    if (it == slot_tracker_.slots().end()) {
      RecordCheck("ModemInitialize", false, init_ms,
                  base::StringPrintf("slot %d present", config_.slot),
                  "slot not found", "Requested --slot not discovered");
      FinishCurrentPass();
      return;
    }
    selected_slot_ = it->first;
  } else {
    selected_slot_ = slot_tracker_.slots().begin()->first;
  }

  const auto& info = slot_tracker_.slots().at(*selected_slot_);
  initial_slot_active_ = info.IsActive();
  RecordCheck(
      "ModemInitialize", true, init_ms, ">=1 eUICC slot",
      base::StringPrintf("slots=%zu slot=%d eid=%s active=%s",
                         slot_tracker_.slots().size(),
                         static_cast<int>(*selected_slot_),
                         info.eid().empty() ? "<empty>" : info.eid().c_str(),
                         info.IsActive() ? "true" : "false"),
      "Modem and eUICC slot initialized");

  BuildStepQueue();
  RunNextStep();
}

void LpaVerifyDaemon::EnqueueSafeSteps() {
  EnqueueEuiccCheckSteps();
  EnqueueStressSteps();
  EnqueueErrorCheckSteps();
}

void LpaVerifyDaemon::BuildStepQueue() {
  const std::string& m = config_.mode;
  if (m == "init") {
    return;
  } else if (m == "safe") {
    EnqueueSafeSteps();
  } else if (m == "euicc") {
    EnqueueEuiccCheckSteps();
  } else if (m == "stress") {
    EnqueueInitEuiccSteps();
    EnqueueStressSteps();
  } else if (m == "error_checks") {
    EnqueueInitEuiccSteps();
    EnqueueErrorCheckSteps();
  } else if (m == "toggle") {
    EnqueueInitEuiccSteps();
    EnqueueToggleProfileSteps();
  } else if (m == "get_metadata") {
    if (config_.activation_code.empty()) {
      RecordCheck("GetProfileFromActivationCode", false, 0,
                  "non-empty --activation_code", "<empty>",
                  "--activation_code is required");
      return;
    }
    EnqueueInitEuiccSteps();
    EnqueueGetMetadataStep();
  } else if (m == "smds") {
    EnqueueInitEuiccSteps();
    EnqueueSmdsStep();
  } else if (m == "lifecycle") {
    if (config_.activation_code.empty()) {
      RecordCheck("Lifecycle", false, 0, "non-empty --activation_code",
                  "<empty>", "--activation_code is required");
      return;
    }
    EnqueueInitEuiccSteps();
    EnqueueLifecycleSteps();
  } else if (m == "confirmation_code") {
    if (config_.activation_code.empty() || config_.confirmation_code.empty()) {
      RecordCheck("ConfirmationCode", false, 0,
                  "non-empty --activation_code and --confirmation_code",
                  "missing flag(s)",
                  "Both --activation_code and --confirmation_code are "
                  "required");
      return;
    }
    EnqueueInitEuiccSteps();
    EnqueueConfirmationCodeSteps();
  } else if (m == "ppr") {
    if (config_.activation_code.empty()) {
      RecordCheck("PPR", false, 0, "non-empty --activation_code", "<empty>",
                  "--activation_code is required for --mode=ppr");
      return;
    }
    EnqueueInitEuiccSteps();
    EnqueuePprSteps();
  } else if (m == "reset_test_profiles") {
    if (!config_.allow_destructive) {
      RecordCheck("ResetTestProfiles", false, 0, "--allow_destructive=true",
                  "--allow_destructive=false",
                  "Safety guard: refusing ResetMemory without "
                  "--allow_destructive=true");
      return;
    }
    // Fetch EuiccInfo1 before forcing test_mode=true for reset (skip
    // SetTestMode(config_.test_mode) so false doesn't disable a test profile
    // right before ResetMemory).
    steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepGetEuiccInfo1,
                                    weak_factory_.GetWeakPtr()));
    EnqueueResetTestProfilesSteps();
  } else if (m == "delete") {
    if (!config_.allow_destructive || config_.iccid.empty()) {
      RecordCheck("DeleteProfile", false, 0,
                  "--iccid=<ICCID> and --allow_destructive=true",
                  "missing guard or iccid",
                  "Both --iccid and --allow_destructive=true are required");
      return;
    }
    EnqueueInitEuiccSteps();
    EnqueueDeleteSingleIccidStep();
  } else if (m == "all") {
    if (config_.activation_code.empty()) {
      RecordCheck("Config", false, 0,
                  "non-empty --activation_code for --mode=all", "<empty>",
                  "Use --mode=safe for non-destructive checks without an "
                  "activation code, or pass --activation_code for --mode=all");
      return;
    }
    // Omit EnqueueGetMetadataStep() ahead of EnqueueLifecycleSteps():
    // Lpa::GetProfileFromActivationCode retains an authenticated SM-DP+
    // transaction across logical-channel close, which would collide with
    // DownloadProfile on the same activation code. Run --mode=get_metadata
    // separately to verify standalone metadata fetch.
    EnqueueSafeSteps();
    EnqueueLifecycleSteps();
    if (!config_.smds_ac.empty()) {
      EnqueueSmdsStep();
    }
  } else {
    RecordCheck("Config", false, 0, "valid --mode", m, "Unknown --mode value");
  }
}

void LpaVerifyDaemon::RunNextStep() {
  if (step_index_ >= steps_.size()) {
    FinishCurrentPass();
    return;
  }
  StepFn step = std::move(steps_[step_index_++]);
  std::move(step).Run(base::BindOnce(&LpaVerifyDaemon::RunNextStep,
                                     weak_factory_.GetWeakPtr()));
}

void LpaVerifyDaemon::FinishCurrentPass() {
  PrintPassScorecard(current_pass_);
  completed_passes_.push_back(current_pass_);
  // Trigger immediate uninhibit (cancelling ModemMbim's kUninhibitDelay) and
  // tear down after the FIFO uninhibit task runs on this task runner.
  if (mm_proxy_raw_) {
    mm_proxy_raw_->ScheduleUninhibit(base::TimeDelta());
  }
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&LpaVerifyDaemon::CompletePassTeardown,
                                weak_factory_.GetWeakPtr()));
}

void LpaVerifyDaemon::CompletePassTeardown() {
  TeardownCurrentPass();
  pass_index_++;
  if (pass_index_ < pass_queue_.size()) {
    std::cout << "\nWaiting " << kComparePassCooldown.InSeconds()
              << "s for ModemManager uninhibit before next pass...\n"
              << std::flush;
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(
        FROM_HERE,
        base::BindOnce(&LpaVerifyDaemon::StartNextPass,
                       weak_factory_.GetWeakPtr()),
        kComparePassCooldown);
    return;
  }
  StartNextPass();
}

void LpaVerifyDaemon::RunWithEuiccChannel(
    const std::string& step_name,
    hermes::EuiccOp op,
    base::OnceCallback<void(SharedClosure finish_op)> op_fn,
    base::OnceClosure done) {
  CHECK(selected_slot_.has_value());
  const uint32_t slot = *selected_slot_;
  const base::TimeTicks start = base::TimeTicks::Now();
  modem_->ProcessEuiccEvent(
      hermes::EuiccEvent(slot, hermes::EuiccStep::START, op),
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, std::string name,
             uint32_t slot, hermes::EuiccOp op, base::TimeTicks start,
             base::OnceCallback<void(SharedClosure)> op_fn,
             base::OnceClosure done, int start_err) {
            if (!self) {
              return;
            }
            if (start_err != hermes::kSuccess) {
              const int64_t ms =
                  (base::TimeTicks::Now() - start).InMilliseconds();
              self->RecordCheck(
                  name, false, ms, "ProcessEuiccEvent(START) == 0",
                  base::StringPrintf("err=%d (%s)", start_err,
                                     hermes::GetDBusError(start_err)),
                  "Failed to open eUICC logical channel");
#if !USE_QRTR
              // When ModemMbim fails inhibit or shuts down after retries,
              // device_ is null and calling ProcessEuiccEvent(END) would
              // trigger a ~60s Modem::RetryInitialization() stall.
              if (start_err == hermes::kModemManagerError ||
                  start_err == hermes::kModemMessageProcessingError) {
                std::move(done).Run();
                return;
              }
#endif
              self->modem_->ProcessEuiccEvent(
                  hermes::EuiccEvent(slot, hermes::EuiccStep::END, op),
                  base::BindOnce([](base::OnceClosure d,
                                    int /*end_err*/) { std::move(d).Run(); },
                                 std::move(done)));
              return;
            }
            SharedClosure end_cb(base::BindOnce(
                [](base::WeakPtr<LpaVerifyDaemon> s, uint32_t sl,
                   hermes::EuiccOp euicc_op, base::OnceClosure d) {
                  if (!s) {
                    return;
                  }
                  auto finish_end = base::BindOnce(
                      [](base::WeakPtr<LpaVerifyDaemon> s2, uint32_t sl2,
                         hermes::EuiccOp op2, base::OnceClosure d2) {
                        if (!s2) {
                          return;
                        }
                        s2->modem_->ProcessEuiccEvent(
                            hermes::EuiccEvent(sl2, hermes::EuiccStep::END,
                                               op2),
                            base::BindOnce(
                                [](base::OnceClosure final_done, int end_err) {
                                  if (end_err != hermes::kSuccess) {
                                    LOG(WARNING)
                                        << "ProcessEuiccEvent(END) err="
                                        << end_err;
                                  }
                                  std::move(final_done).Run();
                                },
                                std::move(d2)));
                      },
                      s, sl, euicc_op, std::move(d));
                  if (!s->initial_slot_active_) {
                    s->modem_->RestoreActiveSlot(base::BindOnce(
                        [](base::OnceClosure next, int restore_err) {
                          if (restore_err != hermes::kSuccess) {
                            LOG(WARNING)
                                << "RestoreActiveSlot err=" << restore_err;
                          }
                          std::move(next).Run();
                        },
                        std::move(finish_end)));
                    return;
                  }
                  std::move(finish_end).Run();
                },
                self, slot, op, std::move(done)));
            std::move(op_fn).Run(std::move(end_cb));
          },
          weak_factory_.GetWeakPtr(), step_name, slot, op, start,
          std::move(op_fn), std::move(done)));
}

void LpaVerifyDaemon::StepSendNotifications(const std::string& step_name,
                                            base::OnceClosure done) {
  RunWithEuiccChannel(
      step_name, hermes::EuiccOp::UNKNOWN,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, std::string step_name,
             SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->lpa_->SendNotifications(
                self->executor_.get(),
                [self, t0, step_name,
                 end_op = std::move(end_op)](int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  self->RecordCheck(step_name, err == lpa::core::Lpa::kNoError,
                                    ms, "err=0", FormatLpaError(err),
                                    "ES9+.HandleNotification flush");
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr(), step_name),
      std::move(done));
}

void LpaVerifyDaemon::RecordCheck(const std::string& name,
                                  bool passed,
                                  int64_t elapsed_ms,
                                  const std::string& expected,
                                  const std::string& actual,
                                  const std::string& reason) {
  const StepStatus status = passed ? StepStatus::kPass : StepStatus::kFail;
  StepResult step{name, status, elapsed_ms, expected, actual, reason};
  current_pass_.steps.push_back(step);
  PrintStepResult(step);
}

void LpaVerifyDaemon::RecordSkip(const std::string& name,
                                 const std::string& reason) {
  StepResult step{name, StepStatus::kSkip, 0, "", "", reason};
  current_pass_.steps.push_back(step);
  PrintStepResult(step);
}

}  // namespace hermes::tools
