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
constexpr char kBaguetteVersion[] = "2026-12-31-000122_67425ca3bd0829b1f7bdbd5a97ffd45d1c06caab";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "9aa587a2f4e600f15343d7fe8afaf40dc74de4093d8b0733749c0d60b34c3cbd";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "27ed3675e31712fcefbe7c6e64f24c5b472ff88c88b2110a7b87e631f563cc96";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
