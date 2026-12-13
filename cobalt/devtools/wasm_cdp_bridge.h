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

#ifndef COBALT_DEVTOOLS_WASM_CDP_BRIDGE_H_
#define COBALT_DEVTOOLS_WASM_CDP_BRIDGE_H_

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/containers/flat_map.h"
#include "base/memory/raw_ptr.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"
#include "base/values.h"
#include "cobalt/devtools/ws_http_server.h"
#include "third_party/skia/include/core/SkCanvas.h"
#include "third_party/skia/include/core/SkRect.h"
#include "v8/include/v8-context.h"
#include "v8/include/v8-inspector.h"
#include "v8/include/v8-isolate.h"
#include "v8/include/v8-local-handle.h"
#include "v8/include/v8-persistent-handle.h"

namespace cobalt::devtools {

struct OverlayQuad {
  SkRect rect = SkRect::MakeEmpty();
  uint32_t fill_argb = 0;
  uint32_t stroke_argb = 0;
};

// Stateless debug overlay supplied by OTA inspection code (pure geometry,
// colors, and label coordinates; zero UI framework semantics).
struct DebugOverlaySpec {
  std::vector<OverlayQuad> quads;
  std::string label;
  float label_x = 0.0f;
  float label_y = 0.0f;
};

struct KeyEvent {
  std::string type;  // "keyDown", "rawKeyDown", "keyUp", "char"
  std::string key;
  std::string code;
  int windows_virtual_key_code = 0;
};

struct WasmCdpCallbacks {
  // Called on the V8/main thread for every non-V8, non-pixel CDP JSON message.
  // OTA inspection code owns DOM.*, CSS.*, Overlay.*, and custom domains.
  std::function<void(uint64_t conn_id, std::string_view raw_json)>
      on_ota_cdp_message;

  // Called on the V8/main thread for Page.captureScreenshot / screencast.
  // Must return raw PNG bytes of the current host framebuffer.
  std::function<std::vector<uint8_t>()> capture_png;

  // Called on the V8/main thread for Input.dispatchKeyEvent.
  std::function<void(const KeyEvent& event)> on_key_event;

  // Called on the V8/main thread for Emulation.setDeviceMetricsOverride.
  std::function<void(int width, int height)> on_resize;

  // Optional notification when OTA updates or clears the stateless overlay.
  std::function<void()> on_overlay_changed;
};

// Frozen Host-Layer Chrome DevTools Protocol (CDP) bridge for Wasm-native apps.
//
// Owns ONLY 4 framework-agnostic primitives so TV-shipped Cobalt binaries never
// couple to OTA UI frameworks, CSS dialects, Wasm engines, or test runners:
//   1. Loopback HTTP discovery (/json/version, /json/list) + WebSocket server
//   2. Native V8 Inspector (Runtime.*, Debugger.*, Profiler.*, HeapProfiler.*,
//      Console.*, Schema.*)
//   3. Framebuffer PNG readback, key/viewport injection, and stateless debug
//      overlay quad rendering
//   4. Opaque Host <-> OTA CDP JSON pipe (on_ota_cdp_message / SendOtaMessage)
class WasmCdpBridge : public v8_inspector::V8InspectorClient {
 public:
  struct Config {
    uint16_t port = 9222;
    std::string bind_addr = "127.0.0.1";
    std::string target_id = "wasm-main";
    std::string title = "Cobalt Wasm Host";
    std::string url = "https://www.youtube.com/tv";
  };

  WasmCdpBridge(v8::Isolate* isolate,
                v8::Local<v8::Context> context,
                WasmCdpCallbacks callbacks);
  ~WasmCdpBridge() override;

  WasmCdpBridge(const WasmCdpBridge&) = delete;
  WasmCdpBridge& operator=(const WasmCdpBridge&) = delete;

  bool Start(const Config& config);
  void Stop();
  uint16_t port() const { return server_.port(); }

  // Drains queued WebSocket CDP messages on the V8/main thread. No-op when no
  // debugger client is attached. Returns number of events processed.
  size_t PumpMessages();

  // Sends an opaque CDP JSON response or event from OTA back to the client.
  // Pass `conn_id == 0` to broadcast to all attached WebSocket clients.
  void SendOtaMessage(uint64_t conn_id, std::string_view json);

  // Updates or clears the stateless debug overlay painted on top of frames.
  // JSON shape:
  //   {"quads":[{"x":..,"y":..,"w":..,"h":..,"fill":..,"stroke":..}],
  //    "label":"...","labelX":..,"labelY":..}
  // Empty string or "null" clears the overlay.
  void SetDebugOverlayFromJson(std::string_view json);
  void ClearDebugOverlay();
  bool HasDebugOverlay() const;

  // Paints the current stateless debug overlay (if any) onto `canvas`.
  void PaintDebugOverlay(SkCanvas* canvas) const;

  // Emits a Page.screencastFrame notification to active screencast clients.
  void NotifyFramePresented(int viewport_w, int viewport_h);

  // v8_inspector::V8InspectorClient overrides.
  void runMessageLoopOnPause(int context_group_id) override;
  void quitMessageLoopOnPause() override;
  void runIfWaitingForDebugger(int context_group_id) override {}
  v8::Local<v8::Context> ensureDefaultContextInGroup(
      int context_group_id) override;
  double currentTimeMS() override;

 private:
  class SessionChannel;

  struct PendingMsg {
    enum class Kind { kConnect, kMessage, kClose };
    Kind kind = Kind::kMessage;
    uint64_t conn_id = 0;
    std::string payload;
  };

  HttpResponse HandleHttp(std::string_view method, std::string_view path);
  void DispatchOnV8Thread(const PendingMsg& msg);
  bool TryHandleHostMethod(uint64_t conn_id,
                           int64_t id,
                           std::string_view method,
                           const base::Value::Dict& parsed);
  static bool IsV8InspectorDomain(std::string_view method);

  raw_ptr<v8::Isolate> isolate_;
  v8::Global<v8::Context> context_;
  WasmCdpCallbacks callbacks_;
  Config config_;
  WsHttpServer server_;

  std::unique_ptr<v8_inspector::V8Inspector> v8_inspector_;
  base::flat_map<uint64_t, std::unique_ptr<SessionChannel>> v8_sessions_;
  base::flat_map<uint64_t, bool> screencast_active_;
  int screencast_session_id_ = 1;

  mutable base::Lock queue_lock_;
  std::deque<PendingMsg> queue_ GUARDED_BY(queue_lock_);
  std::atomic<bool> paused_in_debugger_{false};

  mutable base::Lock overlay_lock_;
  std::optional<DebugOverlaySpec> overlay_ GUARDED_BY(overlay_lock_);
};

}  // namespace cobalt::devtools

#endif  // COBALT_DEVTOOLS_WASM_CDP_BRIDGE_H_
