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
constexpr char kBaguetteVersion[] = "2026-12-05-000127_f26e77426f979f3d97dd6939d7e069e6054e6708";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "dddbf2c650aab978cb1d4c51c9a0905786458ee3b7e3cd445c4bdf17d1febb95";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "309d773f78676ce668a710cb98351c1670c620cff50c20d2a704ea7ec48ea507";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
