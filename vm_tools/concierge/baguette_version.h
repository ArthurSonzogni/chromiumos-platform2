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
constexpr char kBaguetteVersion[] = "2026-12-15-000106_9fa38865eb0a4ee802c6d7b19dc67209193639f9";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "e577f4e5ceb02270f15575840aca7a2da666452ad9c5f79d8a1a3efd9e701303";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "17a402fe8d9e955e7034bd071644972ea7f673dcd714684339136f4c61a1864b";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
