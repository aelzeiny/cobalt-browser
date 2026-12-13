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

#include "cobalt/devtools/ws_http_server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/base64.h"
#include "base/hash/sha1.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"

namespace cobalt::devtools {
namespace {

constexpr size_t kMaxHttpHeaderBytes = 64 * 1024;
constexpr uint64_t kMaxWsFrameBytes = 32 * 1024 * 1024;

void SetNonBlocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

std::string_view StatusReason(int code) {
  switch (code) {
    case 200:
      return "OK";
    case 400:
      return "Bad Request";
    case 404:
      return "Not Found";
    default:
      return "Internal Server Error";
  }
}

bool IsLoopbackIpv4(const in_addr& addr) {
  return (ntohl(addr.s_addr) & 0xFF000000u) == 0x7F000000u;
}

}  // namespace

WsHttpServer::~WsHttpServer() {
  Stop();
}

// static
std::string WsHttpServer::ComputeWebSocketAccept(std::string_view client_key) {
  static constexpr std::string_view kWsGuid =
      "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  std::string combined = base::StrCat({client_key, kWsGuid});
  base::SHA1Digest digest = base::SHA1Hash(base::as_byte_span(combined));
  return base::Base64Encode(digest);
}

bool WsHttpServer::Start(uint16_t port, std::string_view bind_addr) {
  if (running_.load()) {
    return true;
  }

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  std::string ip(bind_addr);
  if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1 ||
      !IsLoopbackIpv4(addr.sin_addr)) {
    return false;
  }

  if (pipe(wakeup_pipe_) != 0) {
    return false;
  }
  SetNonBlocking(wakeup_pipe_[0]);
  SetNonBlocking(wakeup_pipe_[1]);

  listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) {
    close(wakeup_pipe_[0]);
    close(wakeup_pipe_[1]);
    wakeup_pipe_[0] = -1;
    wakeup_pipe_[1] = -1;
    return false;
  }

  int opt = 1;
  setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
  SetNonBlocking(listen_fd_);

  if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      listen(listen_fd_, 16) != 0) {
    close(listen_fd_);
    listen_fd_ = -1;
    close(wakeup_pipe_[0]);
    close(wakeup_pipe_[1]);
    wakeup_pipe_[0] = -1;
    wakeup_pipe_[1] = -1;
    return false;
  }

  sockaddr_in bound{};
  socklen_t len = sizeof(bound);
  if (getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
    bound_port_ = ntohs(bound.sin_port);
  } else {
    bound_port_ = port;
  }

  running_.store(true);
  io_thread_ = std::thread([this]() { RunLoop(); });
  return true;
}

void WsHttpServer::Stop() {
  if (!running_.exchange(false)) {
    return;
  }
  WakePoll();
  if (io_thread_.joinable()) {
    io_thread_.join();
  }
  {
    base::AutoLock lock(lock_);
    for (auto& [id, conn] : conns_) {
      if (conn->fd >= 0) {
        close(conn->fd);
      }
    }
    conns_.clear();
  }
  if (listen_fd_ >= 0) {
    close(listen_fd_);
    listen_fd_ = -1;
  }
  if (wakeup_pipe_[0] >= 0) {
    close(wakeup_pipe_[0]);
    wakeup_pipe_[0] = -1;
  }
  if (wakeup_pipe_[1] >= 0) {
    close(wakeup_pipe_[1]);
    wakeup_pipe_[1] = -1;
  }
}

void WsHttpServer::WakePoll() {
  if (wakeup_pipe_[1] >= 0) {
    char c = 1;
    ssize_t unused = write(wakeup_pipe_[1], &c, 1);
    (void)unused;
  }
}

bool WsHttpServer::SendRaw(int fd, std::string_view data) {
  std::string_view remaining = data;
  while (!remaining.empty()) {
    ssize_t n = send(fd, remaining.data(), remaining.size(), MSG_NOSIGNAL);
    if (n > 0) {
      remaining.remove_prefix(static_cast<size_t>(n));
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      pollfd pfd{};
      pfd.fd = fd;
      pfd.events = POLLOUT;
      poll(&pfd, 1, 50);
      continue;
    }
    return false;
  }
  return true;
}

bool WsHttpServer::SendWsFrame(int fd,
                               uint8_t opcode,
                               std::string_view payload) {
  std::string frame;
  frame.reserve(payload.size() + 10);
  frame.push_back(static_cast<char>(0x80 | (opcode & 0x0F)));
  if (payload.size() < 126) {
    frame.push_back(static_cast<char>(payload.size()));
  } else if (payload.size() <= 0xFFFF) {
    frame.push_back(static_cast<char>(126));
    frame.push_back(static_cast<char>((payload.size() >> 8) & 0xFF));
    frame.push_back(static_cast<char>(payload.size() & 0xFF));
  } else {
    frame.push_back(static_cast<char>(127));
    uint64_t len = payload.size();
    for (int i = 7; i >= 0; --i) {
      frame.push_back(static_cast<char>((len >> (i * 8)) & 0xFF));
    }
  }
  frame.append(payload);
  return SendRaw(fd, frame);
}

bool WsHttpServer::SendText(uint64_t conn_id, std::string_view text) {
  base::AutoLock lock(lock_);
  auto it = conns_.find(conn_id);
  if (it == conns_.end() || !it->second->is_ws || it->second->fd < 0) {
    return false;
  }
  return SendWsFrame(it->second->fd, 0x1, text);
}

void WsHttpServer::BroadcastText(std::string_view text) {
  base::AutoLock lock(lock_);
  for (auto& [id, conn] : conns_) {
    if (conn->is_ws && conn->fd >= 0) {
      SendWsFrame(conn->fd, 0x1, text);
    }
  }
}

void WsHttpServer::RunLoop() {
  while (running_.load()) {
    std::vector<pollfd> pfds;
    std::vector<uint64_t> conn_ids;
    pfds.push_back({wakeup_pipe_[0], POLLIN, 0});
    pfds.push_back({listen_fd_, POLLIN, 0});
    {
      base::AutoLock lock(lock_);
      for (const auto& [id, conn] : conns_) {
        if (conn->fd >= 0) {
          pfds.push_back({conn->fd, POLLIN, 0});
          conn_ids.push_back(id);
        }
      }
    }

    int rc = poll(pfds.data(), pfds.size(), 100);
    if (rc <= 0) {
      continue;
    }

    if (pfds[0].revents & POLLIN) {
      std::array<char, 64> drain{};
      while (read(wakeup_pipe_[0], drain.data(), drain.size()) > 0) {
      }
    }

    if (pfds[1].revents & POLLIN) {
      while (true) {
        sockaddr_in cli{};
        socklen_t cli_len = sizeof(cli);
        int cfd =
            accept(listen_fd_, reinterpret_cast<sockaddr*>(&cli), &cli_len);
        if (cfd < 0) {
          break;
        }
        SetNonBlocking(cfd);
        base::AutoLock lock(lock_);
        auto conn = std::make_unique<Connection>();
        conn->id = next_conn_id_++;
        conn->fd = cfd;
        conns_[conn->id] = std::move(conn);
      }
    }

    std::vector<uint64_t> to_close;
    for (size_t i = 0; i < conn_ids.size(); ++i) {
      if ((pfds[i + 2].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
        continue;
      }
      uint64_t id = conn_ids[i];
      Connection* conn = nullptr;
      {
        base::AutoLock lock(lock_);
        auto it = conns_.find(id);
        if (it != conns_.end()) {
          conn = it->second.get();
        }
      }
      if (!conn) {
        continue;
      }
      if (!HandleReadable(*conn)) {
        to_close.push_back(id);
      }
    }

    for (uint64_t id : to_close) {
      bool was_ws = false;
      {
        base::AutoLock lock(lock_);
        auto it = conns_.find(id);
        if (it != conns_.end()) {
          was_ws = it->second->is_ws;
          if (it->second->fd >= 0) {
            close(it->second->fd);
          }
          conns_.erase(it);
        }
      }
      if (was_ws && ws_close_handler_) {
        ws_close_handler_(id);
      }
    }
  }
}

bool WsHttpServer::HandleReadable(Connection& conn) {
  std::array<char, 8192> buf{};
  while (true) {
    ssize_t n = recv(conn.fd, buf.data(), buf.size(), 0);
    if (n > 0) {
      conn.recv_buf.append(buf.data(), static_cast<size_t>(n));
      continue;
    }
    if (n == 0) {
      return false;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    return false;
  }

  if (!conn.is_ws) {
    return TryHandleHttp(conn);
  }
  return TryHandleWsFrames(conn);
}

bool WsHttpServer::TryHandleHttp(Connection& conn) {
  const size_t header_end = conn.recv_buf.find("\r\n\r\n");
  if (header_end == std::string::npos) {
    return conn.recv_buf.size() < kMaxHttpHeaderBytes;
  }

  const std::string header_block = conn.recv_buf.substr(0, header_end);
  conn.recv_buf.erase(0, header_end + 4);

  const size_t first_crlf = header_block.find("\r\n");
  const std::string request_line = first_crlf == std::string::npos
                                       ? header_block
                                       : header_block.substr(0, first_crlf);
  const size_t sp1 = request_line.find(' ');
  const size_t sp2 = sp1 == std::string::npos ? std::string::npos
                                              : request_line.find(' ', sp1 + 1);
  if (sp1 == std::string::npos || sp2 == std::string::npos) {
    return false;
  }
  const std::string method = request_line.substr(0, sp1);
  const std::string path = request_line.substr(sp1 + 1, sp2 - sp1 - 1);

  std::string upgrade_val;
  std::string ws_key;
  const std::string_view header_view(header_block);
  size_t pos =
      first_crlf == std::string::npos ? header_view.size() : first_crlf + 2;
  while (pos < header_view.size()) {
    size_t next = header_view.find("\r\n", pos);
    if (next == std::string_view::npos) {
      next = header_view.size();
    }
    std::string_view line = header_view.substr(pos, next - pos);
    size_t colon = line.find(':');
    if (colon != std::string_view::npos) {
      std::string key = base::ToLowerASCII(
          base::TrimWhitespaceASCII(line.substr(0, colon), base::TRIM_ALL));
      std::string_view val =
          base::TrimWhitespaceASCII(line.substr(colon + 1), base::TRIM_ALL);
      if (key == "upgrade") {
        upgrade_val = base::ToLowerASCII(val);
      } else if (key == "sec-websocket-key") {
        ws_key = std::string(val);
      }
    }
    pos = next + 2;
  }

  if (upgrade_val == "websocket" && !ws_key.empty()) {
    const std::string accept = ComputeWebSocketAccept(ws_key);
    const std::string resp =
        base::StrCat({"HTTP/1.1 101 Switching Protocols\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: ",
                      accept, "\r\n\r\n"});
    if (!SendRaw(conn.fd, resp)) {
      return false;
    }
    conn.is_ws = true;
    conn.ws_path = path;
    if (ws_connect_handler_) {
      ws_connect_handler_(conn.id, path);
    }
    if (!conn.recv_buf.empty()) {
      return TryHandleWsFrames(conn);
    }
    return true;
  }

  HttpResponse res;
  if (http_handler_) {
    res = http_handler_(method, path);
  } else {
    res.status_code = 404;
    res.body = "{}";
  }

  const std::string wire = base::StrCat(
      {"HTTP/1.1 ", base::NumberToString(res.status_code), " ",
       StatusReason(res.status_code), "\r\nContent-Type: ", res.content_type,
       "\r\nCache-Control: no-cache\r\nContent-Length: ",
       base::NumberToString(res.body.size()), "\r\nConnection: close\r\n\r\n",
       res.body});
  SendRaw(conn.fd, wire);
  return false;
}

bool WsHttpServer::TryHandleWsFrames(Connection& conn) {
  while (conn.recv_buf.size() >= 2) {
    const uint8_t b0 = static_cast<uint8_t>(conn.recv_buf[0]);
    const uint8_t b1 = static_cast<uint8_t>(conn.recv_buf[1]);
    const bool fin = (b0 & 0x80) != 0;
    const uint8_t opcode = b0 & 0x0F;
    const bool masked = (b1 & 0x80) != 0;
    uint64_t payload_len = b1 & 0x7F;
    size_t offset = 2;

    if (payload_len == 126) {
      if (conn.recv_buf.size() < 4) {
        break;
      }
      payload_len =
          (static_cast<uint64_t>(static_cast<uint8_t>(conn.recv_buf[2])) << 8) |
          static_cast<uint64_t>(static_cast<uint8_t>(conn.recv_buf[3]));
      offset = 4;
    } else if (payload_len == 127) {
      if (conn.recv_buf.size() < 10) {
        break;
      }
      payload_len = 0;
      for (int i = 0; i < 8; ++i) {
        payload_len =
            (payload_len << 8) |
            static_cast<uint64_t>(static_cast<uint8_t>(conn.recv_buf[2 + i]));
      }
      offset = 10;
    }

    const size_t mask_bytes = masked ? 4 : 0;
    if (payload_len > kMaxWsFrameBytes) {
      return false;
    }
    if (conn.recv_buf.size() < offset + mask_bytes + payload_len) {
      break;
    }

    std::array<uint8_t, 4> mask = {0, 0, 0, 0};
    if (masked) {
      for (size_t i = 0; i < 4; ++i) {
        mask[i] = static_cast<uint8_t>(conn.recv_buf[offset + i]);
      }
    }

    std::string payload(static_cast<size_t>(payload_len), '\0');
    const size_t data_off = offset + mask_bytes;
    for (size_t i = 0; i < payload_len; ++i) {
      uint8_t byte = static_cast<uint8_t>(conn.recv_buf[data_off + i]);
      if (masked) {
        byte ^= mask[i & 3];
      }
      payload[i] = static_cast<char>(byte);
    }
    conn.recv_buf.erase(0, data_off + static_cast<size_t>(payload_len));

    if (opcode == 0x8) {
      SendWsFrame(conn.fd, 0x8, "");
      return false;
    }
    if (opcode == 0x9) {
      SendWsFrame(conn.fd, 0xA, payload);
      continue;
    }
    if (opcode == 0xA) {
      continue;
    }
    if (opcode == 0x1 || opcode == 0x2) {
      if (fin) {
        if (ws_message_handler_) {
          ws_message_handler_(conn.id, payload);
        }
      } else {
        conn.in_fragment = true;
        conn.fragmented_msg = std::move(payload);
      }
    } else if (opcode == 0x0 && conn.in_fragment) {
      conn.fragmented_msg.append(payload);
      if (fin) {
        conn.in_fragment = false;
        std::string full = std::move(conn.fragmented_msg);
        conn.fragmented_msg.clear();
        if (ws_message_handler_) {
          ws_message_handler_(conn.id, full);
        }
      }
    }
  }
  return true;
}

}  // namespace cobalt::devtools
