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

#include "cobalt/devtools/wasm_cdp_bridge.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "base/base64.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "base/values.h"
#include "third_party/skia/include/core/SkColor.h"
#include "third_party/skia/include/core/SkPaint.h"
#include "third_party/skia/include/core/SkRRect.h"
#include "third_party/skia/include/core/SkRect.h"
#include "v8/include/v8-initialization.h"
#include "v8/include/v8-microtask-queue.h"

namespace cobalt::devtools {
namespace {

std::string InspectorViewToUtf8(const v8_inspector::StringView& sv) {
  if (sv.is8Bit()) {
    return std::string(reinterpret_cast<const char*>(sv.characters8()),
                       sv.length());
  }
  std::u16string_view u16(reinterpret_cast<const char16_t*>(sv.characters16()),
                          sv.length());
  return base::UTF16ToUTF8(u16);
}

std::string SerializeJson(const base::ValueView& value) {
  return base::WriteJson(value).value_or("{}");
}

double GetDoubleOr(const base::Value::Dict& dict,
                   std::string_view key,
                   double fallback) {
  return dict.FindDouble(key).value_or(fallback);
}

uint32_t GetUint32Or(const base::Value::Dict& dict,
                     std::string_view key,
                     uint32_t fallback) {
  if (std::optional<double> d = dict.FindDouble(key);
      d.has_value() && *d >= 0.0) {
    return static_cast<uint32_t>(*d);
  }
  return fallback;
}

}  // namespace

class WasmCdpBridge::SessionChannel final
    : public v8_inspector::V8Inspector::Channel {
 public:
  SessionChannel(uint64_t conn_id,
                 WsHttpServer* server,
                 v8_inspector::V8Inspector* inspector)
      : conn_id_(conn_id),
        server_(server),
        session_(inspector->connect(
            /*contextGroupId=*/1,
            this,
            v8_inspector::StringView(),
            v8_inspector::V8Inspector::ClientTrustLevel::kFullyTrusted)) {}

  void Dispatch(std::string_view msg) {
    v8_inspector::StringView view(reinterpret_cast<const uint8_t*>(msg.data()),
                                  msg.size());
    session_->dispatchProtocolMessage(view);
  }

  void sendResponse(
      int /*callId*/,
      std::unique_ptr<v8_inspector::StringBuffer> message) override {
    server_->SendText(conn_id_, InspectorViewToUtf8(message->string()));
  }

  void sendNotification(
      std::unique_ptr<v8_inspector::StringBuffer> message) override {
    server_->SendText(conn_id_, InspectorViewToUtf8(message->string()));
  }

  void flushProtocolNotifications() override {}

 private:
  uint64_t conn_id_;
  raw_ptr<WsHttpServer> server_;
  std::unique_ptr<v8_inspector::V8InspectorSession> session_;
};

WasmCdpBridge::WasmCdpBridge(v8::Isolate* isolate,
                             v8::Local<v8::Context> context,
                             WasmCdpCallbacks callbacks)
    : isolate_(isolate),
      context_(isolate, context),
      callbacks_(std::move(callbacks)),
      v8_inspector_(v8_inspector::V8Inspector::create(isolate_, this)) {
  static constexpr char kContextName[] = "CobaltWasmHost";
  v8_inspector::StringView name_view(
      reinterpret_cast<const uint8_t*>(kContextName), sizeof(kContextName) - 1);
  v8_inspector_->contextCreated(
      v8_inspector::V8ContextInfo(context, /*contextGroupId=*/1, name_view));
}

WasmCdpBridge::~WasmCdpBridge() {
  Stop();
  v8_sessions_.clear();
}

bool WasmCdpBridge::Start(const Config& config) {
  config_ = config;
  server_.SetHttpHandler(
      [this](std::string_view method, std::string_view path) {
        return HandleHttp(method, path);
      });
  server_.SetWsConnectHandler([this](uint64_t conn_id, std::string_view path) {
    base::AutoLock lock(queue_lock_);
    queue_.push_back({PendingMsg::Kind::kConnect, conn_id, std::string(path)});
  });
  server_.SetWsMessageHandler(
      [this](uint64_t conn_id, std::string_view message) {
        base::AutoLock lock(queue_lock_);
        queue_.push_back(
            {PendingMsg::Kind::kMessage, conn_id, std::string(message)});
      });
  server_.SetWsCloseHandler([this](uint64_t conn_id) {
    base::AutoLock lock(queue_lock_);
    queue_.push_back({PendingMsg::Kind::kClose, conn_id, ""});
  });
  return server_.Start(config_.port, config_.bind_addr);
}

void WasmCdpBridge::Stop() {
  paused_in_debugger_.store(false);
  server_.Stop();
}

HttpResponse WasmCdpBridge::HandleHttp(std::string_view /*method*/,
                                       std::string_view path) {
  const std::string port_str = base::NumberToString(server_.port());
  const std::string ws_url =
      base::StrCat({"ws://", config_.bind_addr, ":", port_str,
                    "/devtools/page/", config_.target_id});
  const std::string frontend_url =
      base::StrCat({"/devtools/inspector.html?ws=", config_.bind_addr, ":",
                    port_str, "/devtools/page/", config_.target_id});

  if (path == "/json/version") {
    base::Value::Dict body;
    body.Set("Browser", "Cobalt/WasmHost");
    body.Set("Protocol-Version", "1.3");
    body.Set("User-Agent", "Cobalt/WasmHost");
    body.Set("V8-Version", v8::V8::GetVersion());
    body.Set("webSocketDebuggerUrl", ws_url);
    return {200, "application/json; charset=UTF-8", SerializeJson(body)};
  }

  if (path == "/json" || path == "/json/list") {
    base::Value::Dict entry;
    entry.Set("description", "Cobalt Wasm-Native Target");
    entry.Set("devtoolsFrontendUrl", frontend_url);
    entry.Set("id", config_.target_id);
    entry.Set("title", config_.title);
    entry.Set("type", "page");
    entry.Set("url", config_.url);
    entry.Set("webSocketDebuggerUrl", ws_url);
    base::Value::List list;
    list.Append(std::move(entry));
    return {200, "application/json; charset=UTF-8", SerializeJson(list)};
  }

  if (path == "/json/protocol") {
    return {200, "application/json; charset=UTF-8",
            R"({"version":{"major":"1","minor":"3"},"domains":[]})"};
  }

  return {404, "text/plain", "Not Found"};
}

// static
bool WasmCdpBridge::IsV8InspectorDomain(std::string_view method) {
  return base::StartsWith(method, "Runtime.") ||
         base::StartsWith(method, "Debugger.") ||
         base::StartsWith(method, "Profiler.") ||
         base::StartsWith(method, "HeapProfiler.") ||
         base::StartsWith(method, "Console.") ||
         base::StartsWith(method, "Schema.");
}

size_t WasmCdpBridge::PumpMessages() {
  std::deque<PendingMsg> batch;
  {
    base::AutoLock lock(queue_lock_);
    batch.swap(queue_);
  }
  for (const auto& msg : batch) {
    DispatchOnV8Thread(msg);
  }
  return batch.size();
}

void WasmCdpBridge::DispatchOnV8Thread(const PendingMsg& msg) {
  if (msg.kind == PendingMsg::Kind::kConnect) {
    v8_sessions_[msg.conn_id] = std::make_unique<SessionChannel>(
        msg.conn_id, &server_, v8_inspector_.get());
    return;
  }
  if (msg.kind == PendingMsg::Kind::kClose) {
    v8_sessions_.erase(msg.conn_id);
    screencast_active_.erase(msg.conn_id);
    return;
  }

  std::optional<base::Value::Dict> parsed =
      base::JSONReader::ReadDict(msg.payload);
  if (!parsed.has_value()) {
    return;
  }

  const std::string* method_ptr = parsed->FindString("method");
  const std::string_view method = method_ptr ? *method_ptr : std::string_view();
  const int64_t id =
      static_cast<int64_t>(parsed->FindDouble("id").value_or(-1));

  // 1. Native V8 Inspector domains (JS & Wasm debugging/profiling).
  if (IsV8InspectorDomain(method)) {
    auto it = v8_sessions_.find(msg.conn_id);
    if (it != v8_sessions_.end()) {
      it->second->Dispatch(msg.payload);
      isolate_->PerformMicrotaskCheckpoint();
    }
    return;
  }

  // 2. Frozen Host-Layer pixel, input, and viewport primitives.
  if (TryHandleHostMethod(msg.conn_id, id, method, *parsed)) {
    return;
  }

  // 3. Opaque pass-through to OTA (DOM.*, CSS.*, Overlay.*, custom domains).
  if (callbacks_.on_ota_cdp_message) {
    callbacks_.on_ota_cdp_message(msg.conn_id, msg.payload);
    isolate_->PerformMicrotaskCheckpoint();
    return;
  }

  // Fallback when no OTA handler is registered.
  if (id >= 0) {
    base::Value::Dict err;
    err.Set("code", -32601);
    err.Set("message", base::StrCat({"Unhandled: ", method}));
    base::Value::Dict resp;
    resp.Set("id", static_cast<double>(id));
    resp.Set("error", std::move(err));
    server_.SendText(msg.conn_id, SerializeJson(resp));
  }
}

bool WasmCdpBridge::TryHandleHostMethod(uint64_t conn_id,
                                        int64_t id,
                                        std::string_view method,
                                        const base::Value::Dict& parsed) {
  auto send_empty_ok = [&]() {
    base::Value::Dict resp;
    resp.Set("id", static_cast<double>(id));
    resp.Set("result", base::Value::Dict());
    server_.SendText(conn_id, SerializeJson(resp));
  };

  if (method == "Page.captureScreenshot") {
    std::string b64;
    if (callbacks_.capture_png) {
      std::vector<uint8_t> png = callbacks_.capture_png();
      b64 = base::Base64Encode(png);
    }
    base::Value::Dict result;
    result.Set("data", std::move(b64));
    base::Value::Dict resp;
    resp.Set("id", static_cast<double>(id));
    resp.Set("result", std::move(result));
    server_.SendText(conn_id, SerializeJson(resp));
    return true;
  }

  if (method == "Page.startScreencast") {
    screencast_active_[conn_id] = true;
    send_empty_ok();
    return true;
  }

  if (method == "Page.stopScreencast") {
    screencast_active_.erase(conn_id);
    send_empty_ok();
    return true;
  }

  if (method == "Page.screencastFrameAck") {
    send_empty_ok();
    return true;
  }

  if (method == "Input.dispatchKeyEvent") {
    if (const base::Value::Dict* params = parsed.FindDict("params")) {
      KeyEvent ev;
      if (const std::string* t = params->FindString("type")) {
        ev.type = *t;
      } else {
        ev.type = "keyDown";
      }
      if (const std::string* k = params->FindString("key")) {
        ev.key = *k;
      }
      if (const std::string* c = params->FindString("code")) {
        ev.code = *c;
      }
      ev.windows_virtual_key_code =
          params->FindInt("windowsVirtualKeyCode").value_or(0);
      if (callbacks_.on_key_event) {
        callbacks_.on_key_event(ev);
        isolate_->PerformMicrotaskCheckpoint();
      }
    }
    send_empty_ok();
    return true;
  }

  if (method == "Emulation.setDeviceMetricsOverride") {
    if (const base::Value::Dict* params = parsed.FindDict("params")) {
      int w = params->FindInt("width").value_or(0);
      int h = params->FindInt("height").value_or(0);
      if (w > 0 && h > 0 && callbacks_.on_resize) {
        callbacks_.on_resize(w, h);
      }
    }
    send_empty_ok();
    return true;
  }

  return false;
}

void WasmCdpBridge::SendOtaMessage(uint64_t conn_id, std::string_view msg) {
  if (conn_id == 0) {
    server_.BroadcastText(msg);
  } else {
    server_.SendText(conn_id, msg);
  }
}

void WasmCdpBridge::SetDebugOverlayFromJson(std::string_view raw) {
  if (raw.empty() || raw == "null") {
    ClearDebugOverlay();
    return;
  }
  std::optional<base::Value::Dict> parsed = base::JSONReader::ReadDict(raw);
  if (!parsed.has_value()) {
    ClearDebugOverlay();
    return;
  }
  DebugOverlaySpec spec;
  if (const std::string* label = parsed->FindString("label")) {
    spec.label = *label;
  }
  spec.label_x = static_cast<float>(GetDoubleOr(*parsed, "labelX", 0.0));
  spec.label_y = static_cast<float>(GetDoubleOr(*parsed, "labelY", 0.0));
  if (const base::Value::List* quads = parsed->FindList("quads")) {
    for (const base::Value& item : *quads) {
      const base::Value::Dict* q = item.GetIfDict();
      if (!q) {
        continue;
      }
      OverlayQuad oq;
      oq.rect = SkRect::MakeXYWH(static_cast<float>(GetDoubleOr(*q, "x", 0.0)),
                                 static_cast<float>(GetDoubleOr(*q, "y", 0.0)),
                                 static_cast<float>(GetDoubleOr(*q, "w", 0.0)),
                                 static_cast<float>(GetDoubleOr(*q, "h", 0.0)));
      oq.fill_argb = GetUint32Or(*q, "fill", 0x666FA8DCu);
      oq.stroke_argb = GetUint32Or(*q, "stroke", 0xFF3D85C6u);
      spec.quads.push_back(oq);
    }
  }
  {
    base::AutoLock lock(overlay_lock_);
    overlay_ = std::move(spec);
  }
  if (callbacks_.on_overlay_changed) {
    callbacks_.on_overlay_changed();
  }
}

void WasmCdpBridge::ClearDebugOverlay() {
  {
    base::AutoLock lock(overlay_lock_);
    overlay_.reset();
  }
  if (callbacks_.on_overlay_changed) {
    callbacks_.on_overlay_changed();
  }
}

bool WasmCdpBridge::HasDebugOverlay() const {
  base::AutoLock lock(overlay_lock_);
  return overlay_.has_value();
}

void WasmCdpBridge::PaintDebugOverlay(SkCanvas* canvas) const {
  if (!canvas) {
    return;
  }
  std::optional<DebugOverlaySpec> spec;
  {
    base::AutoLock lock(overlay_lock_);
    spec = overlay_;
  }
  if (!spec.has_value()) {
    return;
  }

  SkPaint paint;
  paint.setAntiAlias(true);
  for (const OverlayQuad& q : spec->quads) {
    if (q.rect.isEmpty()) {
      continue;
    }
    if ((q.fill_argb >> 24) > 0) {
      paint.setStyle(SkPaint::kFill_Style);
      paint.setColor(q.fill_argb);
      canvas->drawRect(q.rect, paint);
    }
    if ((q.stroke_argb >> 24) > 0) {
      paint.setStyle(SkPaint::kStroke_Style);
      paint.setStrokeWidth(2.0f);
      paint.setColor(q.stroke_argb);
      canvas->drawRect(q.rect, paint);
    }
  }

  if (!spec->label.empty()) {
    const float pill_w =
        std::min(480.0f, 16.0f + static_cast<float>(spec->label.size()) * 8.0f);
    const float pill_h = 26.0f;
    const float px = std::max(4.0f, spec->label_x);
    const float py = spec->label_y >= pill_h + 6.0f
                         ? spec->label_y - pill_h - 4.0f
                         : spec->label_y + 4.0f;
    SkRRect pill = SkRRect::MakeRectXY(SkRect::MakeXYWH(px, py, pill_w, pill_h),
                                       4.0f, 4.0f);
    paint.setStyle(SkPaint::kFill_Style);
    paint.setColor(0xE6222222);
    canvas->drawRRect(pill, paint);
    paint.setStyle(SkPaint::kStroke_Style);
    paint.setStrokeWidth(1.0f);
    paint.setColor(0xFF4FC3F7);
    canvas->drawRRect(pill, paint);
  }
}

void WasmCdpBridge::NotifyFramePresented(int viewport_w, int viewport_h) {
  if (screencast_active_.empty() || !callbacks_.capture_png) {
    return;
  }
  std::vector<uint8_t> png = callbacks_.capture_png();
  std::string b64 = base::Base64Encode(png);
  const double ts = currentTimeMS() / 1000.0;
  for (const auto& [conn_id, active] : screencast_active_) {
    if (!active) {
      continue;
    }
    base::Value::Dict metadata;
    metadata.Set("offsetTop", 0);
    metadata.Set("pageScaleFactor", 1);
    metadata.Set("deviceWidth", viewport_w);
    metadata.Set("deviceHeight", viewport_h);
    metadata.Set("scrollOffsetX", 0);
    metadata.Set("scrollOffsetY", 0);
    metadata.Set("timestamp", ts);

    base::Value::Dict params;
    params.Set("data", b64);
    params.Set("metadata", std::move(metadata));
    params.Set("sessionId", screencast_session_id_++);

    base::Value::Dict notif;
    notif.Set("method", "Page.screencastFrame");
    notif.Set("params", std::move(params));
    server_.SendText(conn_id, SerializeJson(notif));
  }
}

void WasmCdpBridge::runMessageLoopOnPause(int /*context_group_id*/) {
  paused_in_debugger_.store(true);
  while (paused_in_debugger_.load() && server_.is_running()) {
    if (PumpMessages() == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
}

void WasmCdpBridge::quitMessageLoopOnPause() {
  paused_in_debugger_.store(false);
}

v8::Local<v8::Context> WasmCdpBridge::ensureDefaultContextInGroup(
    int /*context_group_id*/) {
  return context_.Get(isolate_);
}

double WasmCdpBridge::currentTimeMS() {
  return std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace cobalt::devtools
