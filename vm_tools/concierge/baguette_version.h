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
constexpr char kBaguetteVersion[] = "2026-12-08-000145_5af03f0fa956c79c55cdf662e078f508517ec7de";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "ad038e80c8a26d159eb43193dd1a95bc4ca2337048dbe8c5822210a5dd5c1465";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "a451839fd4439e3b2a403945bbaa2e578c5b1deabe597b58168ba4c65d4e13f9";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
