// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef NET_BASE_NEIGHBOR_PROBER_H_
#define NET_BASE_NEIGHBOR_PROBER_H_

#include <memory>
#include <vector>

#include <base/cancelable_callback.h>
#include <base/memory/weak_ptr.h>
#include <base/time/time.h>
#include <brillo/brillo_export.h>

#include "net-base/ip_address.h"
#include "net-base/rtnl_handler.h"

namespace net_base {

// Actively probes L2 reachability of one or more neighbor IP addresses on an
// interface by sending RTNL NUD_PROBE requests after |initial_delay| and every
// |interval| up to |max_attempts| times.
//
// NeighborProber only sends outbound RTM_NEWNEIGH NUD_PROBE requests; the
// caller is responsible for ensuring RTNLHandler is started and for listening
// to the resulting neighbor reachability notifications (e.g., via RTNLListener
// or patchpanel::NeighborLinkMonitor).
//
// IsProbing() remains true from Start() until one |interval| after the final
// probe (giving the kernel time to report NUD_FAILED) or until Stop() is
// called.
class BRILLO_EXPORT NeighborProber {
 public:
  // Creates a NeighborProber for |interface_index| using |rtnl_handler|.
  // Returns nullptr if |rtnl_handler| is null.
  static std::unique_ptr<NeighborProber> Create(
      int interface_index,
      RTNLHandler* rtnl_handler = RTNLHandler::GetInstance());

  ~NeighborProber();

  NeighborProber(const NeighborProber&) = delete;
  NeighborProber& operator=(const NeighborProber&) = delete;

  // Starts (or restarts) a bounded neighbor probe request cycle. Returns false
  // without starting if |ip_addrs| is empty or |max_attempts| <= 0.
  bool Start(std::vector<IPAddress> ip_addrs,
             base::TimeDelta interval,
             int max_attempts,
             base::TimeDelta initial_delay = base::TimeDelta());

  // Cancels any in-flight probe request cycle and sets IsProbing() to false.
  void Stop();

  // Returns true while a probe request cycle is active.
  bool IsProbing() const;

 private:
  NeighborProber(int interface_index, RTNLHandler* rtnl_handler);

  void ScheduleNextProbe(std::vector<IPAddress> ip_addrs,
                         base::TimeDelta interval,
                         int remaining_attempts,
                         base::TimeDelta delay);
  void ProbeTask(std::vector<IPAddress> ip_addrs,
                 base::TimeDelta interval,
                 int remaining_attempts);

  const int interface_index_;
  RTNLHandler* const rtnl_handler_;
  base::CancelableOnceClosure probe_callback_;
  base::WeakPtrFactory<NeighborProber> weak_ptr_factory_{this};
};

}  // namespace net_base

#endif  // NET_BASE_NEIGHBOR_PROBER_H_
