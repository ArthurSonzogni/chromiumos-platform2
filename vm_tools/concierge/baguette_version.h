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
constexpr char kBaguetteVersion[] = "2026-12-01-000521_647353d80900d4f205ad87d738bb9962a4c5a970";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "33b68621f8620e3a7287ad6306e22958bd030f67fa21bd5d3c5333cbb7193f11";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "a410a7e5eb3ddd89e8115b46ab06c7d670e12ef63d4284dc2771abf0c869558f";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
