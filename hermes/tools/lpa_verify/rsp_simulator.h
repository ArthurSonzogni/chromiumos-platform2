// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef HERMES_TOOLS_LPA_VERIFY_RSP_SIMULATOR_H_
#define HERMES_TOOLS_LPA_VERIFY_RSP_SIMULATOR_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <base/synchronization/lock.h>
#include <base/thread_annotations.h>
#include <google-lpa/lpa/card/apdu.h>
#include <google-lpa/lpa/card/euicc_card.h>
#include <google-lpa/lpa/data/proto/euicc_spec_version.pb.h>
#include <google-lpa/lpa/smdx/smdp_client.h>
#include <google-lpa/lpa/smdx/smdp_client_factory.h>
#include <google-lpa/lpa/util/euicc_log.h>
#include <google-lpa/lpa/util/executor.h>

namespace hermes::tools {

// In-process simulated SM-DP+ client that exercises the production
// lpa::smdp::SmdpClient JSON/Base64/hex/statusCodeData parser against
// controlled HTTP responses without requiring a remote server.
// Threading & lifetime: |handler| executes on |exe|'s worker thread inside
// SmdpClient::ExecuteSendHttps, so any state captured by reference in |handler|
// must be synchronized (e.g. atomic/lock) or read only after |exe| is stopped.
// Callers must stop/drain |exe| before destroying this object because
// SmdpClient::ExecuteSendHttps posts raw |this| onto executor().
class SimulatedSmdpClient : public lpa::smdp::SmdpClient {
 public:
  using Handler = std::function<void(const std::string& path,
                                     const std::string& request,
                                     int* out_http_code,
                                     std::string* out_body,
                                     int* out_err)>;

  SimulatedSmdpClient(lpa::util::Executor* exe,
                      lpa::util::EuiccLog* log,
                      Handler handler,
                      std::string smdp_addr = "sim.local",
                      std::string tls_certs_dir = "",
                      const lpa::proto::EuiccSpecVersion& card_version = {});

  lpa::util::EuiccLog* logger() override {
    return log_ ? log_ : lpa::smdp::SmdpClient::logger();
  }
  const std::string& smdp_addr() const { return smdp_addr_; }
  const std::string& tls_certs_dir() const { return tls_certs_dir_; }
  const lpa::proto::EuiccSpecVersion& euicc_spec_ver() const {
    return euicc_spec_ver_;
  }

 protected:
  lpa::util::Executor* executor() override { return exe_; }

  void SendHttps(const std::string& path,
                 const std::string& request,
                 std::function<void(int code, std::string& http_resp, int err)>
                     cb) override;

 private:
  lpa::util::Executor* exe_;
  lpa::util::EuiccLog* log_;
  Handler handler_;
};

// Factory creating SimulatedSmdpClient instances wired to a shared response
// handler.
class SimulatedSmdpFactory : public lpa::smdp::SmdpClientFactory {
 public:
  SimulatedSmdpFactory(lpa::util::Executor* exe,
                       lpa::util::EuiccLog* log,
                       SimulatedSmdpClient::Handler handler);

  std::unique_ptr<lpa::smdp::SmdpClient> NewSmdpClient(
      std::string tls_certs_dir,
      std::string smdp_addr,
      const lpa::proto::EuiccSpecVersion& card_version) override;

 private:
  lpa::util::Executor* exe_;
  lpa::util::EuiccLog* log_;
  SimulatedSmdpClient::Handler handler_;
};

// Minimal in-process simulated EuiccCard exercising production
// EuiccCard::LoadBoundProfilePackage (both legacy single-batch and SGP.22 v2.5
// sequential 1-APDU paths) plus ProfileDownloadTransaction kClientAuthenticated
// cancellation.
// Note: in sequential 1-APDU non-error mode (apdus.size() == 1 &&
// err_call_idx < 0), SendApdus returns BppSuccessResult() (0xBF37) on the first
// APDU starting with tag 0x86, which assumes a single-0x86 / empty-0xA3 BPP so
// EuiccCard::SendBoundProfilePackageCmd finishes immediately.
// Lifetime: callers must stop/drain |exe| before destroying this object
// because EuiccCard::ExecuteSendApdus posts raw |this| onto executor().
class SimulatedEuiccCard : public lpa::card::EuiccCard {
 public:
  using lpa::card::EuiccCard::GetEuiccInfo1;

  SimulatedEuiccCard(lpa::util::Executor* exe, lpa::util::EuiccLog* log);

  const lpa::proto::EuiccSpecVersion& GetCardVersion() override {
    return spec_version_;
  }
  bool IsSimValidAfterEnable() override { return true; }
  bool IsSimValidAfterDisable() override { return true; }
  lpa::util::EuiccLog* logger() override {
    return log_ ? log_ : lpa::card::EuiccCard::logger();
  }

  void GetEuiccChallenge(lpa::util::Executor* exe, BytesCb cb) override;
  void GetEuiccInfo1(lpa::util::Executor* exe, BytesCb cb) override;
  void GetRat(lpa::util::Executor* exe, BytesCb cb) override;
  void AuthenticateServer(const std::string& matching_id,
                          const std::vector<uint8_t>& server_signed_1,
                          const std::vector<uint8_t>& server_signature_1,
                          const std::vector<uint8_t>& ci_pkid,
                          const std::vector<uint8_t>& server_cert,
                          lpa::util::Executor* exe,
                          BytesCb cb) override;
  void PrepareDownload(const std::vector<uint8_t>& hash_cc,
                       const std::vector<uint8_t>& smdp_signed_2,
                       const std::vector<uint8_t>& smdp_signature_2,
                       const std::vector<uint8_t>& smdp_cert,
                       lpa::util::Executor* exe,
                       BytesCb cb) override;
  void CancelSession(std::vector<uint8_t> tx_id,
                     int cancel_reason,
                     lpa::util::Executor* exe,
                     BytesCb cb) override;
  void ListNotifications(int event_types,
                         lpa::util::Executor* exe,
                         NotificationsCb cb) override;
  void RetrieveNotification(int seq_num,
                            lpa::util::Executor* exe,
                            NotificationCb cb) override;
  void RemoveNotificationFromList(int seq_num,
                                  lpa::util::Executor* exe,
                                  SimpleCb cb) override;

  // Injects |error_result| on |call_index| in sequential 1-APDU mode, or on
  // the final response of batch call 0 when |call_index| < batch size.
  void set_bpp_error_result_on_call(int call_index,
                                    std::vector<uint8_t> error_result) {
    base::AutoLock lock(lock_);
    bpp_err_call_index_ = call_index;
    bpp_err_result_ = std::move(error_result);
  }
  void set_has_install_notif(bool v) {
    base::AutoLock lock(lock_);
    has_install_notif_ = v;
  }
  int send_apdus_calls() const {
    base::AutoLock lock(lock_);
    return send_apdus_calls_;
  }
  int total_apdus_sent() const {
    base::AutoLock lock(lock_);
    return total_apdus_sent_;
  }
  int cancel_calls() const {
    base::AutoLock lock(lock_);
    return cancel_calls_;
  }
  int last_cancel_reason() const {
    base::AutoLock lock(lock_);
    return last_cancel_reason_;
  }

 protected:
  lpa::util::Executor* executor() override { return exe_; }
  void SendApdus(std::vector<lpa::card::Apdu> apdus, ApdusCb cb) override;

 private:
  lpa::util::Executor* exe_;
  lpa::util::EuiccLog* log_;
  lpa::proto::EuiccSpecVersion spec_version_;
  mutable base::Lock lock_;
  int bpp_err_call_index_ GUARDED_BY(lock_) = -1;
  std::vector<uint8_t> bpp_err_result_ GUARDED_BY(lock_);
  bool has_install_notif_ GUARDED_BY(lock_) = false;
  int send_apdus_calls_ GUARDED_BY(lock_) = 0;
  int total_apdus_sent_ GUARDED_BY(lock_) = 0;
  int cancel_calls_ GUARDED_BY(lock_) = 0;
  int last_cancel_reason_ GUARDED_BY(lock_) = -1;
};

}  // namespace hermes::tools

#endif  // HERMES_TOOLS_LPA_VERIFY_RSP_SIMULATOR_H_
