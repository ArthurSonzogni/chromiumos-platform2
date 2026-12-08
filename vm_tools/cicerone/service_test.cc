// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "vm_tools/cicerone/service.h"

#include <vector>

#include <google/protobuf/repeated_field.h>
#include <gtest/gtest.h>
#include <vm_cicerone/cicerone_service.pb.h>
#include <vm_protos/proto_bindings/container_guest.grpc.pb.h>

#include "vm_tools/cicerone/virtual_machine.h"

namespace vm_tools::cicerone {
namespace {

TEST(ServiceTest, FilterContainerFeaturesBaguetteStripsImeFeatures) {
  google::protobuf::RepeatedField<int> features;
  features.Add(vm_tools::cicerone::ContainerFeature::UNKNOWN);
  features.Add(vm_tools::cicerone::ContainerFeature::ENABLE_GTK3_IME_SUPPORT);
  features.Add(vm_tools::cicerone::ContainerFeature::ENABLE_QT_IME_SUPPORT);
  features.Add(
      vm_tools::cicerone::ContainerFeature::ENABLE_VIRTUAL_KEYBOARD_SUPPORT);

  EXPECT_EQ(FilterContainerFeatures(VirtualMachine::VmType::BAGUETTE, features),
            std::vector<vm_tools::container::ContainerFeature>(
                {vm_tools::container::ContainerFeature::UNKNOWN}));
}

TEST(ServiceTest, FilterContainerFeaturesBaguetteAllImeFeaturesFiltered) {
  google::protobuf::RepeatedField<int> features;
  features.Add(vm_tools::cicerone::ContainerFeature::ENABLE_GTK3_IME_SUPPORT);
  features.Add(vm_tools::cicerone::ContainerFeature::ENABLE_QT_IME_SUPPORT);
  features.Add(
      vm_tools::cicerone::ContainerFeature::ENABLE_VIRTUAL_KEYBOARD_SUPPORT);

  EXPECT_TRUE(
      FilterContainerFeatures(VirtualMachine::VmType::BAGUETTE, features)
          .empty());
}

TEST(ServiceTest, FilterContainerFeaturesNonBaguetteForwardsAllFeatures) {
  google::protobuf::RepeatedField<int> features;
  features.Add(vm_tools::cicerone::ContainerFeature::UNKNOWN);
  features.Add(vm_tools::cicerone::ContainerFeature::ENABLE_GTK3_IME_SUPPORT);
  features.Add(vm_tools::cicerone::ContainerFeature::ENABLE_QT_IME_SUPPORT);
  features.Add(
      vm_tools::cicerone::ContainerFeature::ENABLE_VIRTUAL_KEYBOARD_SUPPORT);

  const std::vector<vm_tools::container::ContainerFeature> expected = {
      vm_tools::container::ContainerFeature::UNKNOWN,
      vm_tools::container::ContainerFeature::ENABLE_GTK3_IME_SUPPORT,
      vm_tools::container::ContainerFeature::ENABLE_QT_IME_SUPPORT,
      vm_tools::container::ContainerFeature::ENABLE_VIRTUAL_KEYBOARD_SUPPORT,
  };

  EXPECT_EQ(FilterContainerFeatures(VirtualMachine::VmType::TERMINA, features),
            expected);
  EXPECT_EQ(
      FilterContainerFeatures(VirtualMachine::VmType::BRUSCHETTA, features),
      expected);
}

}  // namespace
}  // namespace vm_tools::cicerone
