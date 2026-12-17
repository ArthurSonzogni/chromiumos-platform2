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
constexpr char kBaguetteVersion[] = "2026-12-17-000119_9035c6ec79702cab6aa62e729e86b5f5f92f5c70";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "749ba17112d3d224fa9069f0a2b3da0afc052c72f815b9e0eaceca510cf7c5a7";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "5dfb122bf9ac67416bf1713277a7a3d530140d58a84e6d499c3e47931711c1fd";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
