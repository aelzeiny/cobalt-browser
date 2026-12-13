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

#ifndef COBALT_BROWSER_DEVTOOLS_COBALT_DEVTOOLS_MANAGER_DELEGATE_H_
#define COBALT_BROWSER_DEVTOOLS_COBALT_DEVTOOLS_MANAGER_DELEGATE_H_

#include <cstdint>
#include <string>
#include <string_view>

#include "base/containers/flat_map.h"
#include "base/containers/span.h"
#include "base/functional/callback.h"
#include "cobalt/shell/browser/shell_devtools_manager_delegate.h"

namespace cobalt {

// Hybrid-mode DevToolsManagerDelegate for Cobalt.
//
// Standard Blink/Chromium CDP traffic flows straight through untouched.
// Wasm-native surfaces (for example, an embedded opaque surface tag) can
// register an opaque CDP pipe for a custom domain prefix (or explicit method
// claim) without adding any UI-framework or Wasm-engine semantics to Cobalt.
class CobaltDevToolsManagerDelegate
    : public content::ShellDevToolsManagerDelegate {
 public:
  // Called with (channel_id, raw_cdp_json). Returns true if the OTA pipe
  // claimed the message; false falls through to Chromium/Blink DevTools.
  using OpaqueCdpHandler =
      base::RepeatingCallback<bool(uint64_t channel_id,
                                   std::string_view method,
                                   std::string_view raw_json)>;

  explicit CobaltDevToolsManagerDelegate(
      content::BrowserContext* browser_context);
  ~CobaltDevToolsManagerDelegate() override;

  CobaltDevToolsManagerDelegate(const CobaltDevToolsManagerDelegate&) = delete;
  CobaltDevToolsManagerDelegate& operator=(
      const CobaltDevToolsManagerDelegate&) = delete;

  // Registers or clears the opaque Host <-> OTA CDP handler for this delegate.
  void SetOpaqueCdpHandler(OpaqueCdpHandler handler);

  // Encodes an opaque CDP JSON response or event from OTA into CBOR and
  // dispatches it to `channel_id` (or broadcasts to all attached clients when
  // `channel_id == 0`). Returns false if encoding fails or `channel_id` is not
  // attached.
  bool SendOtaMessage(uint64_t channel_id, std::string_view raw_json);

  // content::DevToolsManagerDelegate overrides.
  void ClientAttached(
      content::DevToolsAgentHostClientChannel* channel) override;
  void ClientDetached(
      content::DevToolsAgentHostClientChannel* channel) override;
  void HandleCommand(content::DevToolsAgentHostClientChannel* channel,
                     base::span<const uint8_t> message,
                     NotHandledCallback callback) override;

 private:
  uint64_t next_channel_id_ = 1;
  base::flat_map<content::DevToolsAgentHostClientChannel*, uint64_t>
      channel_to_id_;
  base::flat_map<uint64_t, content::DevToolsAgentHostClientChannel*>
      id_to_channel_;
  OpaqueCdpHandler opaque_cdp_handler_;
};

}  // namespace cobalt

#endif  // COBALT_BROWSER_DEVTOOLS_COBALT_DEVTOOLS_MANAGER_DELEGATE_H_
