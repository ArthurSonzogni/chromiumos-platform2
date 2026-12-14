// Copyright 2021 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef IMAGELOADER_GLOBAL_CONTEXT_H_
#define IMAGELOADER_GLOBAL_CONTEXT_H_

#include <memory>

namespace imageloader {

class GlobalContext {
 public:
  GlobalContext() = default;
  // Clears the current global pointer if this instance is active.
  virtual ~GlobalContext();

  GlobalContext(const GlobalContext&) = delete;
  GlobalContext& operator=(const GlobalContext&) = delete;

  // Sets the curernt instance as the global one.
  void SetAsCurrent();

  // Returns the ponter to the current global instance of this object.
  static GlobalContext* Current();

  // Returns whether we're running an official build (true) or an dev-signed
  // image (false).
  virtual bool IsOfficialBuild() const;

 private:
  static GlobalContext* g_ctx_;
};

}  // namespace imageloader

#endif  // IMAGELOADER_GLOBAL_CONTEXT_H_
