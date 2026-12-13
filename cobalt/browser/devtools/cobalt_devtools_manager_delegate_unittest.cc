// Copyright 2026 The Cobalt Authors. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "cobalt/browser/devtools/cobalt_devtools_manager_delegate.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "base/functional/bind.h"
#include "base/strings/string_util.h"
#include "base/test/bind.h"
#include "content/public/browser/devtools_agent_host_client_channel.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/inspector_protocol/crdtp/json.h"
#include "third_party/inspector_protocol/crdtp/span.h"

namespace cobalt {
namespace {

class FakeClientChannel : public content::DevToolsAgentHostClientChannel {
 public:
  void DispatchProtocolMessageToClient(std::vector<uint8_t> message) override {
    std::string json;
    ASSERT_TRUE(crdtp::json::ConvertCBORToJSON(
                    crdtp::span<uint8_t>(message.data(), message.size()), &json)
                    .ok());
    sent_json_.push_back(std::move(json));
  }
  content::DevToolsAgentHost* GetAgentHost() override { return nullptr; }
  content::DevToolsAgentHostClient* GetClient() override { return nullptr; }

  const std::vector<std::string>& sent_json() const { return sent_json_; }

 private:
  std::vector<std::string> sent_json_;
};

std::vector<uint8_t> JsonToCbor(std::string_view json) {
  std::vector<uint8_t> cbor;
  EXPECT_TRUE(
      crdtp::json::ConvertJSONToCBOR(
          crdtp::span<uint8_t>(reinterpret_cast<const uint8_t*>(json.data()),
                               json.size()),
          &cbor)
          .ok());
  return cbor;
}

TEST(CobaltDevToolsManagerDelegateTest, FallsThroughWhenNoPipeRegistered) {
  CobaltDevToolsManagerDelegate delegate(nullptr);
  FakeClientChannel channel;
  delegate.ClientAttached(&channel);

  std::vector<uint8_t> cbor =
      JsonToCbor(R"({"id":1,"method":"DOM.getDocument"})");
  bool fell_through = false;
  delegate.HandleCommand(
      &channel, cbor,
      base::BindLambdaForTesting(
          [&](base::span<const uint8_t> msg) { fell_through = !msg.empty(); }));

  EXPECT_TRUE(fell_through);
  delegate.ClientDetached(&channel);
}

TEST(CobaltDevToolsManagerDelegateTest,
     RoutesClaimedCommandsToOpaquePipeAndFallsThroughOthers) {
  CobaltDevToolsManagerDelegate delegate(nullptr);
  FakeClientChannel channel;
  delegate.ClientAttached(&channel);

  std::string captured_method;
  std::string captured_json;
  delegate.SetOpaqueCdpHandler(base::BindLambdaForTesting(
      [&](uint64_t channel_id, std::string_view method,
          std::string_view raw_json) -> bool {
        if (!base::StartsWith(method, "WasmSurface.")) {
          return false;
        }
        captured_method = std::string(method);
        captured_json = std::string(raw_json);
        return delegate.SendOtaMessage(
            channel_id, R"({"id":7,"result":{"surfaceCount":1}})");
      }));

  // 1. Standard Blink command falls straight through untouched.
  std::vector<uint8_t> blink_cbor =
      JsonToCbor(R"({"id":2,"method":"Runtime.enable"})");
  bool blink_fell_through = false;
  delegate.HandleCommand(
      &channel, blink_cbor,
      base::BindLambdaForTesting(
          [&](base::span<const uint8_t>) { blink_fell_through = true; }));
  EXPECT_TRUE(blink_fell_through);
  EXPECT_TRUE(channel.sent_json().empty());

  // 2. Claimed Wasm-native command routes to opaque OTA pipe and responds.
  std::vector<uint8_t> wasm_cbor =
      JsonToCbor(R"({"id":7,"method":"WasmSurface.getTree"})");
  bool wasm_fell_through = false;
  delegate.HandleCommand(
      &channel, wasm_cbor,
      base::BindLambdaForTesting(
          [&](base::span<const uint8_t>) { wasm_fell_through = true; }));
  EXPECT_FALSE(wasm_fell_through);
  EXPECT_EQ(captured_method, "WasmSurface.getTree");
  EXPECT_NE(captured_json.find("WasmSurface.getTree"), std::string::npos);
  ASSERT_EQ(channel.sent_json().size(), 1u);
  EXPECT_NE(channel.sent_json()[0].find("surfaceCount"), std::string::npos);

  delegate.ClientDetached(&channel);
}

}  // namespace
}  // namespace cobalt
