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
constexpr char kBaguetteVersion[] = "2026-12-28-000128_0121cc575a3cf781a25a1c5b08d6a9fa2ac6e196";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "938ab02564cc68d6b607a49a79d11a97d7205727330a7be42f99990af39d96c5";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "112db45350b22a89c0d66bb756e635bf9e1baa95bc44d6712f4c7d18653421e7";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
