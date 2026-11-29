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
constexpr char kBaguetteVersion[] = "2026-11-29-000121_1b3e1790af4b464d08c97ef2d388c0698389fac2";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "bb1425afe88427431aff8f0159db65a6f7ce99c738dc04d9b7fb67fab50f354e";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "cfd30783e4bb4f20312fb379260b02575c1995da61a4ff1be0a896512d55d338";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
