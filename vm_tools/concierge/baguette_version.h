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
constexpr char kBaguetteVersion[] = "2026-12-20-000103_6a1b89b982c5a18a11775ebfd599992ac3fa0204";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "642695dfa006b27508b6c220db7adf098f35e8fdb3af53b245ffcc5febe18c0f";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "e6e58ab2dd55d42147a9a072d71f70dc8bad80afaf7f974116865c50e40dd2dd";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
