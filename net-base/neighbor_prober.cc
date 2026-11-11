// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "net-base/neighbor_prober.h"

#include <memory>
#include <utility>

#include <base/functional/bind.h>
#include <base/location.h>
#include <base/logging.h>
#include <base/memory/ptr_util.h>
#include <base/task/single_thread_task_runner.h>

namespace net_base {

// static
std::unique_ptr<NeighborProber> NeighborProber::Create(
    int interface_index, RTNLHandler* rtnl_handler) {
  if (!rtnl_handler) {
    return nullptr;
  }
  return base::WrapUnique(new NeighborProber(interface_index, rtnl_handler));
}

NeighborProber::NeighborProber(int interface_index, RTNLHandler* rtnl_handler)
    : interface_index_(interface_index), rtnl_handler_(rtnl_handler) {}

NeighborProber::~NeighborProber() = default;

bool NeighborProber::Start(std::vector<IPAddress> ip_addrs,
                           base::TimeDelta interval,
                           int max_attempts,
                           base::TimeDelta initial_delay) {
  if (ip_addrs.empty() || max_attempts <= 0) {
    return false;
  }
  ScheduleNextProbe(std::move(ip_addrs), interval, max_attempts, initial_delay);
  return true;
}

void NeighborProber::Stop() {
  probe_callback_.Cancel();
}

bool NeighborProber::IsProbing() const {
  // A default-constructed base::CancelableOnceClosure reports
  // IsCancelled() == true, so IsProbing() is initially false before Start().
  return !probe_callback_.IsCancelled();
}

void NeighborProber::ScheduleNextProbe(std::vector<IPAddress> ip_addrs,
                                       base::TimeDelta interval,
                                       int remaining_attempts,
                                       base::TimeDelta delay) {
  probe_callback_.Reset(
      base::BindOnce(&NeighborProber::ProbeTask, weak_ptr_factory_.GetWeakPtr(),
                     std::move(ip_addrs), interval, remaining_attempts));
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(
      FROM_HERE, probe_callback_.callback(), delay);
}

void NeighborProber::ProbeTask(std::vector<IPAddress> ip_addrs,
                               base::TimeDelta interval,
                               int remaining_attempts) {
  if (remaining_attempts <= 0) {
    Stop();
    return;
  }
  for (const auto& addr : ip_addrs) {
    if (!rtnl_handler_->ProbeNeighbor(interface_index_, addr)) {
      LOG(WARNING) << "Failed to send neighbor probe message for " << addr
                   << " on interface index " << interface_index_;
    }
  }
  ScheduleNextProbe(std::move(ip_addrs), interval, remaining_attempts - 1,
                    interval);
}

}  // namespace net_base
