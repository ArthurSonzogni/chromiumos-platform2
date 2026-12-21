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
constexpr char kBaguetteVersion[] = "2026-12-21-000124_2a09b5975f423e4e1b16b6a1501120509b7d2822";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "195149a5495b094592c6628ac2ff01a7b3351b1d40fdd46cedc34c9cbe9e0b1b";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "d8cfcc520874360d1f954e8b9e11ea4ac63e98aa470eb6c24f86da7543f0a335";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
