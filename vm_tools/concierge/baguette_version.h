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
constexpr char kBaguetteVersion[] = "2026-11-28-000110_9906a7958e3aecec23ab9e7bc9c6ebf2cd80be7f";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "5f1d66c0e6ee07e61bd3d1f1608c635bb5c1b143104f90593287ce89be71f63f";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "aaaff0285e95af76dda2f6afd8598b5efb5bafd1e9633016d130ac8d4c1f30be";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
