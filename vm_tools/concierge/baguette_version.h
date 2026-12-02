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
constexpr char kBaguetteVersion[] = "2026-12-02-000102_8451ed2084e198dc05312f48f64fda37f092114c";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "b40c4e0ba77de5afc252b1256fb0b970bb3ea126db757e7e7ce6815bb2fdc44d";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "6c021bea8d030572e14f338f944093de06721db3c3c7a6d9d938f7d5d43ffed9";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
