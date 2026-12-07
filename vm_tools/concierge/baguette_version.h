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
constexpr char kBaguetteVersion[] = "2026-12-07-000114_f37fd4e508556bf78c10026a23e721c50d2f001e";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "4206a04ab31e9f4beee67a5da93e523dd9790a4e90e6f57ca90a608ada86a3df";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "19071808f015ab5120d1e62ad8c86531c2953a9bf35eaea8c66d359b2cc147c4";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
