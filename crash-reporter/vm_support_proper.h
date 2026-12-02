// Copyright 2020 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CRASH_REPORTER_VM_SUPPORT_PROPER_H_
#define CRASH_REPORTER_VM_SUPPORT_PROPER_H_

#include <memory>
#include <optional>
#include <string>

#include <base/types/expected.h>
#include <vm_protos/proto_bindings/vm_crash.grpc.pb.h>

#include "crash-reporter/vm_support.h"

namespace brillo {
class KeyValueStore;
}
enum class CrashCollectionStatus;

class VmSupportProper : public VmSupport {
 public:
  VmSupportProper();

  void AddMetadata(UserCollector* collector) override;

  void FinishCrash(const base::FilePath& crash_meta_path) override;

  bool GetMetricsConsent() override;

  base::expected<void, CrashCollectionStatus> ShouldDump(pid_t pid) override;

  void SetBaguetteMode(bool baguette_mode) override;

  std::optional<base::FilePath> ResolveExecutablePath(pid_t pid) const override;

  static const char kFilterConfigPath[];
  static const char kBaguetteFilterConfigPath[];

 private:
  friend class VmSupportProperTest;

  base::expected<void, CrashCollectionStatus> InRootProcessNamespace(pid_t pid);
  base::expected<void, CrashCollectionStatus> PassesFilterConfig(pid_t pid);

  void ProcessFileData(const base::FilePath& crash_meta_path,
                       const brillo::KeyValueStore& metadata,
                       const std::string& key,
                       vm_tools::cicerone::CrashReport* crash_report);

  std::unique_ptr<vm_tools::cicerone::CrashListener::Stub> stub_;
  bool baguette_mode_ = false;
};

#endif  // CRASH_REPORTER_VM_SUPPORT_PROPER_H_
