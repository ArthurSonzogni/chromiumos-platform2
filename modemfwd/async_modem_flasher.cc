// Copyright 2024 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "modemfwd/async_modem_flasher.h"

#include <string>
#include <utility>

#include <base/functional/bind.h>

namespace modemfwd {

AsyncModemFlasher::AsyncModemFlasher(std::unique_ptr<ModemFlasher> flasher)
    : flasher_(std::move(flasher)), thread_("async-flasher") {
  CHECK(thread_.Start());
}

AsyncModemFlasher::~AsyncModemFlasher() {
  weak_ptr_factory_.InvalidateWeakPtrs();
  stopping_.Set();
  thread_.Stop();
  flasher_.reset();
}

void AsyncModemFlasher::ShouldFlash(
    scoped_refptr<Modem> modem,
    base::OnceCallback<void(bool, brillo::ErrorPtr)> callback) {
  auto result = std::make_shared<std::pair<bool, brillo::ErrorPtr>>();
  thread_.task_runner()->PostTaskAndReply(
      FROM_HERE,
      base::BindOnce(&AsyncModemFlasher::ShouldFlashOnThread,
                     base::Unretained(this), modem, result),
      base::BindOnce(&AsyncModemFlasher::OnShouldFlashResult,
                     weak_ptr_factory_.GetWeakPtr(), std::move(callback),
                     result));
}

void AsyncModemFlasher::BuildFlashConfig(
    scoped_refptr<Modem> modem,
    std::optional<std::string> carrier_override_uuid,
    base::OnceCallback<void(std::unique_ptr<FlashConfig>, brillo::ErrorPtr)>
        callback) {
  auto result = std::make_shared<
      std::pair<std::unique_ptr<FlashConfig>, brillo::ErrorPtr>>();
  thread_.task_runner()->PostTaskAndReply(
      FROM_HERE,
      base::BindOnce(&AsyncModemFlasher::BuildFlashConfigOnThread,
                     base::Unretained(this), modem, carrier_override_uuid,
                     result),
      base::BindOnce(&AsyncModemFlasher::OnBuildFlashConfigResult,
                     weak_ptr_factory_.GetWeakPtr(), std::move(callback),
                     result));
}

void AsyncModemFlasher::RunFlash(
    scoped_refptr<Modem> modem,
    std::unique_ptr<FlashConfig> flash_cfg,
    base::OnceCallback<void(bool, base::TimeDelta, brillo::ErrorPtr)>
        callback) {
  CHECK(flash_cfg);
  auto result =
      std::make_shared<std::tuple<bool, base::TimeDelta, brillo::ErrorPtr>>();
  thread_.task_runner()->PostTaskAndReply(
      FROM_HERE,
      base::BindOnce(&AsyncModemFlasher::RunFlashOnThread,
                     base::Unretained(this), modem, std::move(flash_cfg),
                     result),
      base::BindOnce(&AsyncModemFlasher::OnRunFlashResult,
                     weak_ptr_factory_.GetWeakPtr(), std::move(callback),
                     result));
}

void AsyncModemFlasher::ShouldFlashOnThread(
    scoped_refptr<Modem> modem,
    std::shared_ptr<std::pair<bool, brillo::ErrorPtr>> result) {
  CHECK(thread_.task_runner()->RunsTasksInCurrentSequence());
  if (stopping_.IsSet()) {
    return;
  }
  result->first = flasher_->ShouldFlash(modem.get(), &result->second);
}

void AsyncModemFlasher::OnShouldFlashResult(
    base::OnceCallback<void(bool, brillo::ErrorPtr)> callback,
    std::shared_ptr<std::pair<bool, brillo::ErrorPtr>> result) {
  CHECK(!thread_.task_runner()->RunsTasksInCurrentSequence());
  std::move(callback).Run(result->first, std::move(result->second));
}

void AsyncModemFlasher::BuildFlashConfigOnThread(
    scoped_refptr<Modem> modem,
    std::optional<std::string> carrier_override_uuid,
    std::shared_ptr<std::pair<std::unique_ptr<FlashConfig>, brillo::ErrorPtr>>
        result) {
  CHECK(thread_.task_runner()->RunsTasksInCurrentSequence());
  if (stopping_.IsSet()) {
    return;
  }
  result->first = flasher_->BuildFlashConfig(modem.get(), carrier_override_uuid,
                                             &result->second);
}

void AsyncModemFlasher::OnBuildFlashConfigResult(
    base::OnceCallback<void(std::unique_ptr<FlashConfig>, brillo::ErrorPtr)>
        callback,
    std::shared_ptr<std::pair<std::unique_ptr<FlashConfig>, brillo::ErrorPtr>>
        result) {
  CHECK(!thread_.task_runner()->RunsTasksInCurrentSequence());
  std::move(callback).Run(std::move(result->first), std::move(result->second));
}

void AsyncModemFlasher::RunFlashOnThread(
    scoped_refptr<Modem> modem,
    std::unique_ptr<FlashConfig> flash_cfg,
    std::shared_ptr<std::tuple<bool, base::TimeDelta, brillo::ErrorPtr>>
        result) {
  CHECK(thread_.task_runner()->RunsTasksInCurrentSequence());
  if (stopping_.IsSet()) {
    return;
  }
  std::get<0>(*result) = flasher_->RunFlash(
      modem.get(), *flash_cfg, &std::get<1>(*result), &std::get<2>(*result));
}

void AsyncModemFlasher::OnRunFlashResult(
    base::OnceCallback<void(bool, base::TimeDelta, brillo::ErrorPtr)> callback,
    std::shared_ptr<std::tuple<bool, base::TimeDelta, brillo::ErrorPtr>>
        result) {
  CHECK(!thread_.task_runner()->RunsTasksInCurrentSequence());
  std::move(callback).Run(std::get<0>(*result), std::get<1>(*result),
                          std::move(std::get<2>(*result)));
}

}  // namespace modemfwd
