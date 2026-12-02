// Copyright 2019 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// The generic failure collector collects issues that anomaly_detector catches
// that manifest as a single line logged to a log file.
// The flow looks like this:
// 1. One of the parsers in anomaly_detector flag an issue
// 2. anomaly_detector invokes crash_reporter with an appropriate flag
// 3. crash_reporter invokes a GenericFailureCollector instance

#ifndef CRASH_REPORTER_GENERIC_FAILURE_COLLECTOR_H_
#define CRASH_REPORTER_GENERIC_FAILURE_COLLECTOR_H_

#include <memory>
#include <optional>
#include <string>

#include <base/memory/ref_counted.h>
#include <base/memory/scoped_refptr.h>
#include <gtest/gtest_prod.h>  // for FRIEND_TEST
#include <metrics/metrics_library.h>

#include "crash-reporter/crash_collector.h"

enum class CrashCollectionStatus;

// Generic failure collector.
class GenericFailureCollector : public CrashCollector {
 public:
  explicit GenericFailureCollector(
      const scoped_refptr<
          base::RefCountedData<std::unique_ptr<MetricsLibraryInterface>>>&
          metrics_lib);
  GenericFailureCollector(const GenericFailureCollector&) = delete;
  GenericFailureCollector& operator=(const GenericFailureCollector&) = delete;

  ~GenericFailureCollector() override;

  // Collects generic failure.
  CrashCollectionStatus Collect(const std::string& exec_name) {
    return CollectFull(exec_name, exec_name, std::nullopt,
                       /*use_log_conf_file=*/true);
  }

  // Collects generic failure with a weight specified.
  CrashCollectionStatus CollectWithWeight(const std::string& exec_name,
                                          std::optional<int> weight) {
    return CollectFull(exec_name, exec_name, weight,
                       /*use_log_conf_file=*/true);
  }

  // All the bells and whistles.
  // exec_name is the string used for filenames on disk.
  // log_key_name is a key used for the exec_name as passed to GetLogContents
  // if weight is not nullopt, the "weight" key is set to that value.
  // if use_collectors is false, log contents will be extracted from stdin.
  // if vm_type is set and non-empty, "vm_type" upload data is set to it.
  CrashCollectionStatus CollectFull(
      const std::string& exec_name,
      const std::string& log_key_name,
      std::optional<int> weight,
      bool use_log_conf_file,
      std::optional<std::string> vm_type = std::nullopt);

  struct HandlerInfoOptions {
    bool suspend_failure = false;
    bool auth_failure = false;
    bool dlc_service_failure = false;
    bool modem_failure = false;
    bool modemfwd_failure = false;
    bool recovery_failure = false;
    bool hermes_failure = false;
    std::string arc_service_failure;
    std::string service_failure;
    bool guest_oom_event = false;
    std::string vm_type;
    bool tethering_failure = false;
    bool browser_hang = false;
    int32_t weight;
  };

  // Returns the severity level and product group of the crash.
  CrashCollector::ComputedCrashSeverity ComputeSeverity(
      const std::string& exec_name) override;

  static CollectorInfo GetHandlerInfo(
      const HandlerInfoOptions& options,
      const scoped_refptr<
          base::RefCountedData<std::unique_ptr<MetricsLibraryInterface>>>&
          metrics_lib);

 protected:
  std::string failure_report_path_;
  std::string exec_name_;
  std::string log_key_name_;
  std::optional<int> weight_;

 private:
  friend class GenericFailureCollectorTest;
  friend class ArcGenericFailureCollectorTest;
  FRIEND_TEST(GenericFailureCollectorTest, SuspendExecName);
  FRIEND_TEST(GenericFailureCollectorTest, CollectOKMainServiceFailure);
  FRIEND_TEST(GenericFailureCollectorTest, CollectOKPreStart);
  FRIEND_TEST(GenericFailureCollectorTest, CollectOK_UploadWeightedUMA);

  static const char* const kGenericFailure;
  static const char* const kAuthFailure;
  static const char* const kCryptohome;
  static const char* const kDlcServiceFailure;
  static const char* const kSuspendFailure;
  static const char* const kServiceFailure;
  static const char* const kArcServiceFailure;
  static const char* const kModemFailure;
  static const char* const kModemfwdFailure;
  static const char* const kGuestOomEvent;
  static const char* const kHermesFailure;
  static const char* const kTetheringFailure;
  static const char* const kBrowserHang;

  // Generic failure dump consists only of the signature.
  CrashCollectionStatus LoadGenericFailure(std::string* content,
                                           std::string* signature);
};

#endif  // CRASH_REPORTER_GENERIC_FAILURE_COLLECTOR_H_
