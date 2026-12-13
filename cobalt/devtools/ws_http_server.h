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

#ifndef COBALT_DEVTOOLS_WS_HTTP_SERVER_H_
#define COBALT_DEVTOOLS_WS_HTTP_SERVER_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include "base/containers/flat_map.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"

namespace cobalt::devtools {

struct HttpResponse {
  int status_code = 200;
  std::string content_type = "application/json; charset=UTF-8";
  std::string body;
};

using HttpHandler =
    std::function<HttpResponse(std::string_view method, std::string_view path)>;
using WsConnectHandler =
    std::function<void(uint64_t conn_id, std::string_view path)>;
using WsMessageHandler =
    std::function<void(uint64_t conn_id, std::string_view message)>;
using WsCloseHandler = std::function<void(uint64_t conn_id)>;

// Minimal loopback-only POSIX HTTP/1.1 + RFC 6455 WebSocket server for
// Blink-free Cobalt DevTools (CDP) hosts. Has no Blink, //content, or //net
// dependencies so standalone Wasm hosts can embed it directly.
class WsHttpServer {
 public:
  WsHttpServer() = default;
  ~WsHttpServer();

  WsHttpServer(const WsHttpServer&) = delete;
  WsHttpServer& operator=(const WsHttpServer&) = delete;

  void SetHttpHandler(HttpHandler handler) {
    http_handler_ = std::move(handler);
  }
  void SetWsConnectHandler(WsConnectHandler handler) {
    ws_connect_handler_ = std::move(handler);
  }
  void SetWsMessageHandler(WsMessageHandler handler) {
    ws_message_handler_ = std::move(handler);
  }
  void SetWsCloseHandler(WsCloseHandler handler) {
    ws_close_handler_ = std::move(handler);
  }

  // Binds on loopback `bind_addr`:`port` (pass 0 for an ephemeral port) and
  // starts the background accept/poll I/O thread. Non-loopback addresses are
  // rejected to keep CDP transport restricted to local debugging / adb forward.
  bool Start(uint16_t port = 9222, std::string_view bind_addr = "127.0.0.1");
  void Stop();

  uint16_t port() const { return bound_port_; }
  bool is_running() const { return running_.load(); }

  // Thread-safe RFC 6455 text frame senders.
  bool SendText(uint64_t conn_id, std::string_view text);
  void BroadcastText(std::string_view text);

  // Computes RFC 6455 Sec-WebSocket-Accept for a client Sec-WebSocket-Key.
  static std::string ComputeWebSocketAccept(std::string_view client_key);

 private:
  struct Connection {
    uint64_t id = 0;
    int fd = -1;
    bool is_ws = false;
    std::string ws_path;
    std::string recv_buf;
    std::string fragmented_msg;
    bool in_fragment = false;
  };

  void RunLoop();
  bool HandleReadable(Connection& conn);
  bool TryHandleHttp(Connection& conn);
  bool TryHandleWsFrames(Connection& conn);
  bool SendRaw(int fd, std::string_view data);
  bool SendWsFrame(int fd, uint8_t opcode, std::string_view payload);
  void WakePoll();

  HttpHandler http_handler_;
  WsConnectHandler ws_connect_handler_;
  WsMessageHandler ws_message_handler_;
  WsCloseHandler ws_close_handler_;

  int listen_fd_ = -1;
  int wakeup_pipe_[2] = {-1, -1};
  uint16_t bound_port_ = 0;
  std::atomic<bool> running_{false};
  std::thread io_thread_;

  base::Lock lock_;
  uint64_t next_conn_id_ GUARDED_BY(lock_) = 1;
  base::flat_map<uint64_t, std::unique_ptr<Connection>> conns_
      GUARDED_BY(lock_);
};

}  // namespace cobalt::devtools

#endif  // COBALT_DEVTOOLS_WS_HTTP_SERVER_H_
