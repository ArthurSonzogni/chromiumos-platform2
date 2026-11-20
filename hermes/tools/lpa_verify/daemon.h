// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef HERMES_TOOLS_LPA_VERIFY_DAEMON_H_
#define HERMES_TOOLS_LPA_VERIFY_DAEMON_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <base/functional/callback.h>
#include <base/memory/weak_ptr.h>
#include <base/threading/thread.h>
#include <base/time/time.h>
#include <brillo/daemons/dbus_daemon.h>
#include <google-lpa/lpa/card/euicc_card.h>
#include <google-lpa/lpa/core/lpa.h>
#include <google-lpa/lpa/smdx/smdp_client_factory.h>
#include <google-lpa/lpa/util/looper.h>

#include "hermes/euicc_event.h"
#include "hermes/euicc_interface.h"
#include "hermes/euicc_manager_interface.h"
#include "hermes/euicc_slot_info.h"
#include "hermes/executor.h"
#include "hermes/logger.h"
#include "hermes/modem_manager_proxy.h"
#include "hermes/smdp.h"
#include "hermes/smds.h"
#include "hermes/tools/lpa_verify/types.h"

namespace glib_bridge {
struct GlibBridge;
}  // namespace glib_bridge

namespace hermes::tools {

class SimulatedSmdpFactory;

// Tracks eUICC physical slots reported by ModemMbim/ModemQrtr during
// Initialize(), mirroring hermes::Manager.
class SlotTracker : public hermes::EuiccManagerInterface {
 public:
  void OnEuiccUpdated(uint8_t physical_slot,
                      hermes::EuiccSlotInfo slot_info) override;
  void OnEuiccRemoved(uint8_t physical_slot) override;
  void OnLogicalSlotUpdated(uint8_t physical_slot,
                            std::optional<uint8_t> logical_slot) override;

  void Clear() { slots_.clear(); }
  const std::map<uint8_t, hermes::EuiccSlotInfo>& slots() const {
    return slots_;
  }

 private:
  std::map<uint8_t, hermes::EuiccSlotInfo> slots_;
};

// Standalone verification daemon that links directly against libhermes and
// google-lpa identically to hermesd, running real-modem verification passes
// across legacy and GSMA SGP.22 v2.5 modes.
class LpaVerifyDaemon : public brillo::DBusDaemon, public ResultRecorder {
 public:
  explicit LpaVerifyDaemon(VerifierConfig config);
  ~LpaVerifyDaemon() override;

  static bool IsSupportedMode(const std::string& mode);

  // ResultRecorder overrides:
  void RecordCheck(const std::string& name,
                   bool passed,
                   int64_t elapsed_ms,
                   const std::string& expected,
                   const std::string& actual,
                   const std::string& reason) override;
  void RecordSkip(const std::string& name, const std::string& reason) override;

 protected:
  int OnInit() override;
  int OnEventLoopStarted() override;
  void OnShutdown(int* exit_code) override;

 private:
  using StepFn = base::OnceCallback<void(base::OnceClosure done)>;

  std::string TlsCertsDir() const;
  std::unique_ptr<lpa::core::Lpa> BuildLpaInstance(
      lpa::card::EuiccCard* card,
      lpa::smdp::SmdpClientFactory* smdp_factory,
      bool sgp22_v25_enabled);
  void TeardownCurrentPass();
  void ResetAuxSimulator();

  void StartNextPass();
  void OnInitTimeout(uint64_t gen);
  void OnModemInitialized(uint64_t gen, int err);
  void OnSlotsReady(uint64_t gen, int64_t init_ms);
  void BuildStepQueue();
  void RunNextStep();
  void FinishCurrentPass();
  void CompletePassTeardown();

  // Runs |op_fn| bracketed by ProcessEuiccEvent(START) and
  // ProcessEuiccEvent(END), guaranteeing ModemManager channel release even on
  // failure.
  void RunWithEuiccChannel(
      const std::string& step_name,
      hermes::EuiccOp op,
      base::OnceCallback<void(SharedClosure finish_op)> op_fn,
      base::OnceClosure done);

  // Shared notification-flush step used by eUICC and profile flows.
  void StepSendNotifications(const std::string& step_name,
                             base::OnceClosure done);

  // Enqueues all non-destructive checks safe on production eSIMs.
  void EnqueueSafeSteps();

  // eUICC & modem inspection steps (euicc_checks.cc).
  void EnqueueInitEuiccSteps();
  void EnqueueEuiccCheckSteps();
  void StepGetEid(base::OnceClosure done);
  void StepGetEuiccInfo1(base::OnceClosure done);
  void StepGetEuiccInformation(base::OnceClosure done);
  void StepConfiguredAddresses(base::OnceClosure done);
  void StepDeviceCapabilities(base::OnceClosure done);
  void StepSetTestMode(bool enabled,
                       const std::string& step_name,
                       base::OnceClosure done);
  void StepGetInstalledProfiles(base::OnceClosure done);
  void StepGetRat(base::OnceClosure done);
  void StepListNotifications(base::OnceClosure done);

  // Concurrency and lifecycle stress steps (stress.cc).
  void EnqueueStressSteps();
  void StepStressConcurrentQueue(base::OnceClosure done);
  void StepStressCallbackReentrancy(base::OnceClosure done);
  void StepStressTeardownCycles(base::OnceClosure done);
  void RunTeardownCycle(int iter, base::TimeTicks t0, SharedClosure end_op);

  // Protocol error-handling and parser checks (error_checks.cc).
  void EnqueueErrorCheckSteps();
  void StepInvalidActivationCode(base::OnceClosure done);
  void StepErrorRealEuiccMalformedJson(base::OnceClosure done);
  void StepErrorSmdpAndParsers(base::OnceClosure done);
  void StepErrorBppAndCancel(base::OnceClosure done);
  void StepErrorLpaToBrillo(base::OnceClosure done);
  void RunErrorChecksOnWorker(
      base::OnceCallback<std::vector<StepResult>()> work_fn,
      base::OnceClosure done);
  void OnWorkerErrorChecksComplete(base::OnceClosure done,
                                   std::vector<StepResult> results);

  // Installed profile management steps (profile_manage.cc).
  enum class ProfileOpOutcome {
    kFailed,
    kMutatedUnverified,
    kVerified,
  };

  void EnqueueToggleProfileSteps();
  void EnqueueResetTestProfilesSteps();
  void EnqueueDeleteSingleIccidStep();
  void RunSetProfileEnabled(bool enable,
                            const std::string& step_name,
                            const std::string& iccid,
                            base::OnceCallback<void(ProfileOpOutcome)> done,
                            bool expect_auto_delete = false);
  void RunDuplicateProfileStateGuard(bool enable,
                                     const std::string& step_name,
                                     const std::string& iccid,
                                     base::OnceClosure done);
  void RunDeleteProfile(const std::string& iccid, base::OnceClosure done);
  void RunDeleteProfileAfterDisable(const std::string& iccid,
                                    base::OnceClosure done);
  void StepToggleExistingProfile(base::OnceClosure done);
  void StepSetNicknameAndVerify(const std::string& nickname,
                                base::OnceClosure done);
  void StepEnableInstalledProfile(base::OnceClosure done);
  void StepEnableAlreadyEnabled(base::OnceClosure done);
  void StepDisableInstalledProfile(base::OnceClosure done);
  void StepDisableAlreadyDisabled(base::OnceClosure done);
  void StepCleanupInstalledProfile(base::OnceClosure done);
  void StepResetTestProfiles(base::OnceClosure done);
  void StepVerifyNoTestingProfiles(base::OnceClosure done);

  // Live SM-DP+/SM-DS profile download flows (profile_download.cc).
  void EnqueueGetMetadataStep();
  void EnqueueSmdsStep();
  void EnqueueLifecycleSteps();
  void EnqueueConfirmationCodeSteps();
  void EnqueuePprSteps();
  void StepGetProfileMetadata(base::OnceClosure done);
  void StepGetPendingFromSmds(base::OnceClosure done);
  void StepBadMatchingIdAbort(base::OnceClosure done);
  void StepDuplicateInstallCheck(base::OnceClosure done);
  void StepTestProfileInProd(base::OnceClosure done);
  void StepDownloadProfile(const std::string& step_name,
                           const std::string& cc,
                           bool allow_policy_rules,
                           base::OnceClosure done);
  void StepConfirmationCodeSequence(base::OnceClosure done);
  void StepPprAttemptWithoutConsent(base::OnceClosure done);
  void StepPprRetryWithConsent(base::OnceClosure done);

  VerifierConfig config_;
  std::unique_ptr<glib_bridge::GlibBridge> glib_bridge_;
  hermes::Logger logger_;
  std::unique_ptr<hermes::Executor> executor_;
  std::unique_ptr<hermes::SmdpFactory> smdp_factory_;
  std::unique_ptr<hermes::SmdsFactory> smds_factory_;
  SlotTracker slot_tracker_;
  hermes::ModemManagerProxy* mm_proxy_raw_ = nullptr;
  std::unique_ptr<hermes::EuiccInterface> modem_;
  std::unique_ptr<lpa::core::Lpa> lpa_;
  std::unique_ptr<lpa::util::Looper> aux_smdp_exe_;
  std::unique_ptr<SimulatedSmdpFactory> aux_smdp_factory_;
  std::unique_ptr<lpa::core::Lpa> aux_lpa_;

  std::vector<bool> pass_queue_;
  size_t pass_index_ = 0;
  std::vector<PassSnapshot> completed_passes_;
  PassSnapshot current_pass_;

  uint64_t init_timeout_gen_ = 0;
  base::TimeTicks init_start_;
  std::optional<uint8_t> selected_slot_;
  bool initial_slot_active_ = true;
  bool all_passes_completed_ = false;

  std::vector<StepFn> steps_;
  size_t step_index_ = 0;
  std::vector<uint8_t> last_rat_bytes_;
  std::string installed_iccid_;
  uint32_t installed_ppr_rules_ = 0;
  std::string lifecycle_orig_enabled_iccid_;
  bool lifecycle_orig_blocks_disable_ = false;
  bool ppr_rejected_without_consent_ = false;

  std::unique_ptr<base::Thread> error_check_thread_;

  base::WeakPtrFactory<LpaVerifyDaemon> weak_factory_;
};

}  // namespace hermes::tools

#endif  // HERMES_TOOLS_LPA_VERIFY_DAEMON_H_
