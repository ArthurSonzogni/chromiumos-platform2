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
constexpr char kBaguetteVersion[] = "2026-12-22-000102_7d89eefc7d21900e2a9df81115f7bc72aee785c7";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "1567762b16902a6f2e97adef3722da22f6a322f25f1f3c1004f638f98fa1dfa5";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "ee302e309dc8b705bdab1b1110298a6b9c9e9b5450eb238cfb3f54f95782b1be";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
