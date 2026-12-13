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

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "base/base64.h"
#include "base/json/json_reader.h"
#include "base/strings/strcat.h"
#include "base/values.h"
#include "gin/test/v8_test.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "third_party/skia/include/core/SkColor.h"
#include "third_party/skia/include/core/SkImageInfo.h"
#include "third_party/skia/include/core/SkSurface.h"

namespace cobalt::devtools {
namespace {

int ConnectLoopback(uint16_t port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  timeval tv{};
  tv.tv_sec = 5;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

std::string HttpGet(uint16_t port, std::string_view path) {
  int fd = ConnectLoopback(port);
  if (fd < 0) {
    return "";
  }
  std::string req = base::StrCat(
      {"GET ", path,
       " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"});
  ssize_t unused = send(fd, req.data(), req.size(), 0);
  (void)unused;
  std::string resp;
  std::array<char, 4096> buf{};
  ssize_t n = 0;
  while ((n = recv(fd, buf.data(), buf.size(), 0)) > 0) {
    resp.append(buf.data(), static_cast<size_t>(n));
  }
  close(fd);
  size_t body_pos = resp.find("\r\n\r\n");
  return body_pos == std::string::npos ? "" : resp.substr(body_pos + 4);
}

class TestWsClient {
 public:
  ~TestWsClient() { Close(); }

  bool Connect(uint16_t port, std::string_view path) {
    fd_ = ConnectLoopback(port);
    if (fd_ < 0) {
      return false;
    }
    std::string req =
        base::StrCat({"GET ", path,
                      " HTTP/1.1\r\n"
                      "Host: 127.0.0.1\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                      "Sec-WebSocket-Version: 13\r\n\r\n"});
    if (send(fd_, req.data(), req.size(), 0) !=
        static_cast<ssize_t>(req.size())) {
      Close();
      return false;
    }
    std::string headers;
    std::array<char, 1024> buf{};
    while (headers.find("\r\n\r\n") == std::string::npos) {
      ssize_t n = recv(fd_, buf.data(), buf.size(), 0);
      if (n <= 0) {
        Close();
        return false;
      }
      headers.append(buf.data(), static_cast<size_t>(n));
    }
    size_t end = headers.find("\r\n\r\n");
    if (headers.find("101 Switching Protocols") == std::string::npos) {
      Close();
      return false;
    }
    recv_buf_ = headers.substr(end + 4);
    return true;
  }

  bool SendText(std::string_view payload) {
    std::string frame;
    frame.push_back(static_cast<char>(0x81));
    if (payload.size() < 126) {
      frame.push_back(static_cast<char>(0x80 | payload.size()));
    } else {
      frame.push_back(static_cast<char>(0x80 | 126));
      frame.push_back(static_cast<char>((payload.size() >> 8) & 0xFF));
      frame.push_back(static_cast<char>(payload.size() & 0xFF));
    }
    constexpr std::array<uint8_t, 4> kMask = {0x37, 0xFA, 0x21, 0x3D};
    for (uint8_t b : kMask) {
      frame.push_back(static_cast<char>(b));
    }
    for (size_t i = 0; i < payload.size(); ++i) {
      frame.push_back(
          static_cast<char>(static_cast<uint8_t>(payload[i]) ^ kMask[i & 3]));
    }
    return send(fd_, frame.data(), frame.size(), 0) ==
           static_cast<ssize_t>(frame.size());
  }

  std::optional<std::string> ReadTextWithPump(WasmCdpBridge* bridge) {
    for (int attempt = 0; attempt < 200; ++attempt) {
      bridge->PumpMessages();
      if (recv_buf_.size() >= 2) {
        uint64_t len = static_cast<uint8_t>(recv_buf_[1]) & 0x7F;
        size_t off = 2;
        if (len == 126 && recv_buf_.size() >= 4) {
          len =
              (static_cast<uint64_t>(static_cast<uint8_t>(recv_buf_[2])) << 8) |
              static_cast<uint64_t>(static_cast<uint8_t>(recv_buf_[3]));
          off = 4;
        }
        if (recv_buf_.size() >= off + len) {
          std::string out = recv_buf_.substr(off, static_cast<size_t>(len));
          recv_buf_.erase(0, off + static_cast<size_t>(len));
          return out;
        }
      }
      std::array<char, 4096> buf{};
      ssize_t n = recv(fd_, buf.data(), buf.size(), MSG_DONTWAIT);
      if (n > 0) {
        recv_buf_.append(buf.data(), static_cast<size_t>(n));
        continue;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return std::nullopt;
  }

  void Close() {
    if (fd_ >= 0) {
      close(fd_);
      fd_ = -1;
    }
  }

 private:
  int fd_ = -1;
  std::string recv_buf_;
};

using WasmCdpBridgeTest = gin::V8Test;

TEST_F(WasmCdpBridgeTest, Rfc6455WebSocketAcceptVector) {
  EXPECT_EQ(WsHttpServer::ComputeWebSocketAccept("dGhlIHNhbXBsZSBub25jZQ=="),
            "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

TEST_F(WasmCdpBridgeTest, RejectsNonLoopbackBindAddress) {
  v8::Isolate* isolate = instance_->isolate();
  v8::HandleScope scope(isolate);
  WasmCdpBridge bridge(isolate, isolate->GetCurrentContext(), {});
  WasmCdpBridge::Config cfg;
  cfg.port = 0;
  cfg.bind_addr = "0.0.0.0";
  EXPECT_FALSE(bridge.Start(cfg));
}

TEST_F(WasmCdpBridgeTest, FourPrimitivesEndToEnd) {
  v8::Isolate* isolate = instance_->isolate();
  v8::HandleScope scope(isolate);

  std::vector<KeyEvent> received_keys;
  int resized_w = 0;
  int resized_h = 0;
  std::vector<std::string> ota_messages;
  uint64_t last_ota_conn_id = 0;

  WasmCdpBridge* bridge_ptr = nullptr;
  WasmCdpCallbacks cbs;
  cbs.capture_png = []() { return std::vector<uint8_t>{0x89, 'P', 'N', 'G'}; };
  cbs.on_key_event = [&](const KeyEvent& ev) { received_keys.push_back(ev); };
  cbs.on_resize = [&](int w, int h) {
    resized_w = w;
    resized_h = h;
  };
  cbs.on_ota_cdp_message = [&](uint64_t conn_id, std::string_view raw_json) {
    last_ota_conn_id = conn_id;
    ota_messages.emplace_back(raw_json);
    bridge_ptr->SendOtaMessage(conn_id,
                               R"({"id":4,"result":{"root":{"nodeId":1001}}})");
  };

  WasmCdpBridge bridge(isolate, isolate->GetCurrentContext(), std::move(cbs));
  bridge_ptr = &bridge;

  WasmCdpBridge::Config cfg;
  cfg.port = 0;
  cfg.target_id = "wasm-test";
  cfg.title = "Test Wasm App";
  ASSERT_TRUE(bridge.Start(cfg));
  ASSERT_GT(bridge.port(), 0);

  // Primitive 1: HTTP discovery (/json/version and /json/list).
  std::string version_body = HttpGet(bridge.port(), "/json/version");
  std::optional<base::Value::Dict> version_json =
      base::JSONReader::ReadDict(version_body);
  ASSERT_TRUE(version_json.has_value());
  EXPECT_EQ(*version_json->FindString("Protocol-Version"), "1.3");

  std::string list_body = HttpGet(bridge.port(), "/json/list");
  std::optional<base::Value::List> list_json =
      base::JSONReader::ReadList(list_body);
  ASSERT_TRUE(list_json.has_value());
  ASSERT_EQ(list_json->size(), 1u);
  EXPECT_EQ(*(*list_json)[0].GetDict().FindString("id"), "wasm-test");

  // Primitive 1: WebSocket connect.
  TestWsClient client;
  ASSERT_TRUE(client.Connect(bridge.port(), "/devtools/page/wasm-test"));

  // Primitive 2: Native V8 Inspector (Runtime.evaluate).
  ASSERT_TRUE(client.SendText(
      R"({"id":1,"method":"Runtime.evaluate","params":{"expression":"6 * 7"}})"));
  auto v8_resp_str = client.ReadTextWithPump(&bridge);
  ASSERT_TRUE(v8_resp_str.has_value());
  auto v8_resp = base::JSONReader::ReadDict(*v8_resp_str);
  ASSERT_TRUE(v8_resp.has_value());
  EXPECT_EQ(v8_resp->FindIntByDottedPath("result.result.value"), 42);

  // Primitive 3: Screenshot, key input, and viewport resize.
  ASSERT_TRUE(client.SendText(R"({"id":2,"method":"Page.captureScreenshot"})"));
  auto shot_str = client.ReadTextWithPump(&bridge);
  ASSERT_TRUE(shot_str.has_value());
  auto shot_json = base::JSONReader::ReadDict(*shot_str);
  ASSERT_TRUE(shot_json.has_value());
  const std::string* b64 = shot_json->FindStringByDottedPath("result.data");
  ASSERT_NE(b64, nullptr);
  EXPECT_EQ(*b64,
            base::Base64Encode(std::vector<uint8_t>{0x89, 'P', 'N', 'G'}));

  ASSERT_TRUE(client.SendText(
      R"({"id":3,"method":"Input.dispatchKeyEvent","params":{"type":"keyDown","key":"ArrowRight","code":"ArrowRight","windowsVirtualKeyCode":39}})"));
  ASSERT_TRUE(client.ReadTextWithPump(&bridge).has_value());
  ASSERT_EQ(received_keys.size(), 1u);
  EXPECT_EQ(received_keys[0].key, "ArrowRight");
  EXPECT_EQ(received_keys[0].windows_virtual_key_code, 39);

  ASSERT_TRUE(client.SendText(
      R"({"id":5,"method":"Emulation.setDeviceMetricsOverride","params":{"width":1920,"height":1080}})"));
  ASSERT_TRUE(client.ReadTextWithPump(&bridge).has_value());
  EXPECT_EQ(resized_w, 1920);
  EXPECT_EQ(resized_h, 1080);

  // Primitive 4: Opaque Host <-> OTA CDP pipe (DOM.* passes through verbatim).
  ASSERT_TRUE(client.SendText(R"({"id":4,"method":"DOM.getDocument"})"));
  auto ota_resp_str = client.ReadTextWithPump(&bridge);
  ASSERT_TRUE(ota_resp_str.has_value());
  ASSERT_EQ(ota_messages.size(), 1u);
  EXPECT_GT(last_ota_conn_id, 0u);
  auto ota_resp = base::JSONReader::ReadDict(*ota_resp_str);
  ASSERT_TRUE(ota_resp.has_value());
  EXPECT_EQ(ota_resp->FindIntByDottedPath("result.root.nodeId"), 1001);

  // Primitive 3 (stateless overlay): Paints quads onto SkCanvas and clears.
  // With labelY=60, the 26px label pill paints at y=30..56 (below the 4..28
  // quad) so both quad and background pixels stay cleanly separable.
  bridge.SetDebugOverlayFromJson(
      R"({"quads":[{"x":4,"y":4,"w":24,"h":24,"fill":4294901760,"stroke":0}],"label":"node","labelX":4,"labelY":60})");
  EXPECT_TRUE(bridge.HasDebugOverlay());
  SkImageInfo info = SkImageInfo::MakeN32Premul(96, 96);
  sk_sp<SkSurface> surface = SkSurfaces::Raster(info);
  ASSERT_TRUE(surface);
  surface->getCanvas()->clear(SK_ColorBLACK);
  bridge.PaintDebugOverlay(surface->getCanvas());
  SkBitmap bmp;
  bmp.allocPixels(info);
  ASSERT_TRUE(surface->readPixels(bmp, 0, 0));
  EXPECT_EQ(bmp.getColor(12, 12), SK_ColorRED);
  EXPECT_EQ(bmp.getColor(90, 90), SK_ColorBLACK);

  bridge.ClearDebugOverlay();
  EXPECT_FALSE(bridge.HasDebugOverlay());
  bridge.Stop();
}

}  // namespace
}  // namespace cobalt::devtools
