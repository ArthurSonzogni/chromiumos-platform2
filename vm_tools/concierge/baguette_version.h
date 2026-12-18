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
constexpr char kBaguetteVersion[] = "2026-12-18-000111_d815d6e017536c65467f096e5a577c510e5a047c";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "a950b67b5f5a538fb40add466d297a3a523bdc0ebcd7a2f04e9d954e98596a5a";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "a4e7b654aa8a17813c4d835a00e77ff3de44527530356cb021784e783f3235f3";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
