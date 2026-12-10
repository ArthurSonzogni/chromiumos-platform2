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
constexpr char kBaguetteVersion[] = "2026-12-10-000516_bdc60c69e434fedea765b4a2b88a18362e4eefb1";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "fd0bdf184fd6afd4fa913861c71e4ad0ea5747ab739c736fea0275e6941fa4e5";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "95ccd7c71de3c8ddec592fce40c4e56da69e812eddff786d55bb82371fd67517";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
