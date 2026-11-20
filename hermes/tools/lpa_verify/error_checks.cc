// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <base/functional/bind.h>
#include <base/functional/callback.h>
#include <base/location.h>
#include <base/memory/weak_ptr.h>
#include <base/strings/stringprintf.h>
#include <base/task/single_thread_task_runner.h>
#include <base/threading/thread.h>
#include <base/time/time.h>
#include <chromeos/dbus/service_constants.h>
#include <google-lpa/lpa/core/lpa.h>
#include <google-lpa/lpa/data/proto/profile_info.pb.h>
#include <google-lpa/lpa/smdx/smdp_client.h>
#include <google-lpa/lpa/util/looper.h>

#include "hermes/tools/lpa_verify/daemon.h"
#include "hermes/tools/lpa_verify/error_checks_sim.h"
#include "hermes/tools/lpa_verify/lpa_format.h"
#include "hermes/tools/lpa_verify/rsp_simulator.h"
#include "hermes/tools/lpa_verify/types.h"

namespace hermes::tools {

void LpaVerifyDaemon::EnqueueErrorCheckSteps() {
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepInvalidActivationCode,
                                  weak_factory_.GetWeakPtr()));
  steps_.push_back(
      base::BindOnce(&LpaVerifyDaemon::StepErrorRealEuiccMalformedJson,
                     weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepErrorSmdpAndParsers,
                                  weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepErrorBppAndCancel,
                                  weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepErrorLpaToBrillo,
                                  weak_factory_.GetWeakPtr()));
}

void LpaVerifyDaemon::StepInvalidActivationCode(base::OnceClosure done) {
  RunWithEuiccChannel(
      "ErrorCheck: DownloadProfile(invalid AC)", hermes::EuiccOp::INSTALL,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            lpa::core::Lpa::DownloadOptions opts;
            self->lpa_->DownloadProfile(
                "not-a-valid-activation-code", std::move(opts),
                self->executor_.get(),
                [self, t0, end_op = std::move(end_op)](
                    lpa::proto::ProfileInfo& /*info*/, int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  const int expected_err =
                      lpa::core::Lpa::kDownloadProfileError +
                      lpa::core::Lpa::kInvalidActivationCode;
                  const bool ok = err == expected_err &&
                                  BrilloErrorCode(err) ==
                                      hermes::kErrorInvalidActivationCode;
                  self->RecordCheck(
                      "ErrorCheck: DownloadProfile(invalid AC)", ok, ms,
                      base::StringPrintf("%d -> %s", expected_err,
                                         hermes::kErrorInvalidActivationCode),
                      FormatLpaError(err),
                      "Negative activation code validation");
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::StepErrorRealEuiccMalformedJson(base::OnceClosure done) {
  RunWithEuiccChannel(
      "ErrorCheck: RealEuicc+MalformedInitAuthJson", hermes::EuiccOp::INSTALL,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            const bool v25 = self->current_pass_.sgp22_v25_enabled;
            auto init_auth_called = std::make_shared<std::atomic<bool>>(false);
            self->ResetAuxSimulator();
            self->aux_smdp_exe_ = std::make_unique<lpa::util::Looper>();
            self->aux_smdp_factory_ = std::make_unique<SimulatedSmdpFactory>(
                self->aux_smdp_exe_.get(), &self->logger_,
                [init_auth_called](const std::string& path,
                                   const std::string& /*req*/, int* http_code,
                                   std::string* body, int* err) {
                  *http_code = 200;
                  *err = lpa::smdp::SmdpClient::kNoError;
                  if (path.find("initiateAuthentication") !=
                      std::string::npos) {
                    init_auth_called->store(true);
                    // Ungated malformed JSON response: rejected before any
                    // ES10b.AuthenticateServer APDU is ever sent to the
                    // physical eUICC in either v2.5 or legacy mode.
                    *body = R"({"header":"not-an-object"})";
                  } else {
                    *body = R"({"header":{"functionExecutionStatus":)"
                            R"({"status":"Executed-Success"}}})";
                  }
                });
            self->aux_lpa_ = self->BuildLpaInstance(
                self->modem_.get(), self->aux_smdp_factory_.get(), v25);
            lpa::core::Lpa::DownloadOptions opts;
            self->aux_lpa_->DownloadProfile(
                "1$sim.local$BADJSON", std::move(opts), self->executor_.get(),
                [self, t0, init_auth_called, end_op = std::move(end_op)](
                    lpa::proto::ProfileInfo& /*info*/, int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  const int kInitAuthMalformed =
                      lpa::core::Lpa::kDownloadProfileError +
                      lpa::smdp::SmdpClient::kInitiateAuthenticationError +
                      lpa::smdp::SmdpClient::kMalformedResponse;
                  const bool called = init_auth_called->load();
                  const bool ok =
                      called && err == kInitAuthMalformed &&
                      BrilloErrorCode(err) == hermes::kErrorMalformedResponse;
                  self->RecordCheck(
                      "ErrorCheck: RealEuicc+MalformedInitAuthJson", ok, ms,
                      base::StringPrintf("initAuthCalled=1 %d -> %s",
                                         kInitAuthMalformed,
                                         hermes::kErrorMalformedResponse),
                      base::StringPrintf("initAuthCalled=%d %s", called,
                                         FormatLpaError(err).c_str()),
                      "Real eUICC GetChallenge+GetEuiccInfo1 paired with "
                      "malformed SM-DP+ JSON");
                  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
                      FROM_HERE, base::BindOnce(
                                     [](base::WeakPtr<LpaVerifyDaemon> s,
                                        SharedClosure done_cb) {
                                       if (!s) {
                                         return;
                                       }
                                       s->ResetAuxSimulator();
                                       done_cb.Run();
                                     },
                                     self, std::move(end_op)));
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::RunErrorChecksOnWorker(
    base::OnceCallback<std::vector<StepResult>()> work_fn,
    base::OnceClosure done) {
  if (!error_check_thread_) {
    error_check_thread_ =
        std::make_unique<base::Thread>("lpa_verify_error_checks");
    if (!error_check_thread_->Start()) {
      error_check_thread_.reset();
      RecordCheck("ErrorCheck: WorkerThreadStart", false, 0,
                  "worker thread started", "base::Thread::Start() failed",
                  "Failed to start worker thread for simulated error checks");
      std::move(done).Run();
      return;
    }
  }
  error_check_thread_->task_runner()->PostTaskAndReplyWithResult(
      FROM_HERE, std::move(work_fn),
      base::BindOnce(&LpaVerifyDaemon::OnWorkerErrorChecksComplete,
                     weak_factory_.GetWeakPtr(), std::move(done)));
}

void LpaVerifyDaemon::OnWorkerErrorChecksComplete(
    base::OnceClosure done, std::vector<StepResult> results) {
  for (const auto& r : results) {
    if (r.status == StepStatus::kSkip) {
      RecordSkip(r.name, r.reason);
    } else {
      RecordCheck(r.name, r.status == StepStatus::kPass, r.elapsed_ms,
                  r.expected, r.actual, r.reason);
    }
  }
  std::move(done).Run();
}

void LpaVerifyDaemon::StepErrorSmdpAndParsers(base::OnceClosure done) {
  RunErrorChecksOnWorker(base::BindOnce(&RunSmdpAndParserErrorChecks,
                                        current_pass_.sgp22_v25_enabled),
                         std::move(done));
}

void LpaVerifyDaemon::StepErrorBppAndCancel(base::OnceClosure done) {
  RunErrorChecksOnWorker(
      base::BindOnce(&RunBppErrorAndCancelChecks,
                     current_pass_.sgp22_v25_enabled, TlsCertsDir()),
      std::move(done));
}

void LpaVerifyDaemon::StepErrorLpaToBrillo(base::OnceClosure done) {
  RunLpaErrorToBrilloChecks(this);
  std::move(done).Run();
}

}  // namespace hermes::tools
