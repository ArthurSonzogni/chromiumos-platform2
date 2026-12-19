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
constexpr char kBaguetteVersion[] = "2026-12-19-000109_04eb905cdc72ded83065e21852de000bf97ec80f";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "90afeebe9d56a3511e87f77dff092265576cd9d35c9bf49d3b3b34c4c3dd3ca3";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "bcf91926a276f29616453645990bd0eca56a8eaa73877d93b93f8dd16fcb9d8f";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
