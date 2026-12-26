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
constexpr char kBaguetteVersion[] = "2026-12-26-000115_76f384f19d7756f8aabacf7b49b5224764adfcdd";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "485cc402c21a91cce76e4075ee545ad658bb04fa77f2fc5152b856eceea4aa8e";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "39c0c860a57e9af7196c566b5c1dc47240c45b0c94fbf16045524bee0426f214";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
