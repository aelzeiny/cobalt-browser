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
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/json/json_reader.h"
#include "base/values.h"
#include "content/public/browser/devtools_agent_host_client_channel.h"
#include "third_party/inspector_protocol/crdtp/json.h"
#include "third_party/inspector_protocol/crdtp/span.h"

namespace cobalt {

CobaltDevToolsManagerDelegate::CobaltDevToolsManagerDelegate(
    content::BrowserContext* browser_context)
    : content::ShellDevToolsManagerDelegate(browser_context) {}

CobaltDevToolsManagerDelegate::~CobaltDevToolsManagerDelegate() = default;

void CobaltDevToolsManagerDelegate::SetOpaqueCdpHandler(
    OpaqueCdpHandler handler) {
  opaque_cdp_handler_ = std::move(handler);
}

void CobaltDevToolsManagerDelegate::ClientAttached(
    content::DevToolsAgentHostClientChannel* channel) {
  content::ShellDevToolsManagerDelegate::ClientAttached(channel);
  if (!channel || channel_to_id_.contains(channel)) {
    return;
  }
  const uint64_t id = next_channel_id_++;
  channel_to_id_.emplace(channel, id);
  id_to_channel_.emplace(id, channel);
}

void CobaltDevToolsManagerDelegate::ClientDetached(
    content::DevToolsAgentHostClientChannel* channel) {
  if (auto it = channel_to_id_.find(channel); it != channel_to_id_.end()) {
    id_to_channel_.erase(it->second);
    channel_to_id_.erase(it);
  }
  content::ShellDevToolsManagerDelegate::ClientDetached(channel);
}

void CobaltDevToolsManagerDelegate::HandleCommand(
    content::DevToolsAgentHostClientChannel* channel,
    base::span<const uint8_t> message,
    NotHandledCallback callback) {
  // Fast path: zero overhead when no Wasm-native OTA pipe is registered.
  if (!opaque_cdp_handler_) {
    std::move(callback).Run(message);
    return;
  }

  auto it = channel_to_id_.find(channel);
  if (it == channel_to_id_.end()) {
    std::move(callback).Run(message);
    return;
  }

  std::string raw_json;
  crdtp::Status status = crdtp::json::ConvertCBORToJSON(
      crdtp::span<uint8_t>(message.data(), message.size()), &raw_json);
  if (!status.ok()) {
    std::move(callback).Run(message);
    return;
  }

  std::optional<base::Value::Dict> parsed =
      base::JSONReader::ReadDict(raw_json);
  const std::string* method = parsed ? parsed->FindString("method") : nullptr;
  if (!method || !opaque_cdp_handler_.Run(it->second, *method, raw_json)) {
    std::move(callback).Run(message);
    return;
  }
}

bool CobaltDevToolsManagerDelegate::SendOtaMessage(uint64_t channel_id,
                                                   std::string_view raw_json) {
  std::vector<uint8_t> cbor;
  crdtp::Status status = crdtp::json::ConvertJSONToCBOR(
      crdtp::span<uint8_t>(reinterpret_cast<const uint8_t*>(raw_json.data()),
                           raw_json.size()),
      &cbor);
  if (!status.ok()) {
    return false;
  }

  if (channel_id == 0) {
    if (id_to_channel_.empty()) {
      return false;
    }
    for (const auto& [id, ch] : id_to_channel_) {
      ch->DispatchProtocolMessageToClient(cbor);
    }
    return true;
  }

  auto it = id_to_channel_.find(channel_id);
  if (it == id_to_channel_.end()) {
    return false;
  }
  it->second->DispatchProtocolMessageToClient(std::move(cbor));
  return true;
}

}  // namespace cobalt
