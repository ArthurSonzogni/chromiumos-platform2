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
constexpr char kBaguetteVersion[] = "2026-12-13-000105_f6bfc63797504109f7c44dc70ec1f80d7621aeb2";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "bbe0ab3014f5cd1d2a2787f82a4f8de437f6b343c03b102118542899aa79b7fa";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "163d5744ed407cd6b206ef24d0d5dfaf89025146436827bd914c754d25fbfff9";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
