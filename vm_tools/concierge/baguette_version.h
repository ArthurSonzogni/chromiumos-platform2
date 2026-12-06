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
constexpr char kBaguetteVersion[] = "2026-12-06-000112_f174844e53ff48f03acaf95bb0a611e869b2f5b3";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "f4fdc2059c812936011f319ca9e821d88d018321d20b1ddf42dfa3d8e7842ff6";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "4ff1699039c7be90482e881267fa657d4081388bbdf0c5040f76658c5dd3e9b2";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
