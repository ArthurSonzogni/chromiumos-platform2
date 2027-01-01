// Copyright 2025 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
#define VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_

// This constant points to the image downloaded for new installations of
// Baguette.
// TODO(crbug.com/393151776): Point to luci recipe and builders that update this
// URL when new images are available.

// clang-format off
constexpr char kBaguetteVersion[] = "2027-01-01-000119_ec66700413e54dabfd5253fc67f3a081c5ab00a1";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "c664f5d790248706e487c561daef782c5eb2b254803f5f130a8b65fca5290a30";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "6aa310bf3bf817eec1d175fff981edcc528ee958dc7e18fe8f5869fb5eacc471";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
