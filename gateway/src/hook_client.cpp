#include "hook_client.h"
#include "e2sm_dapp_definition.h"
#include "protocol.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static bool read_exact(int fd, uint8_t* data, size_t size)
{
  return recv(fd, data, size, MSG_WAITALL) == static_cast<ssize_t>(size);
}

// Reads a frame without its length field. Returns false on end of stream or an invalid length.
static bool read_frame(int fd, std::vector<uint8_t>& frame)
{
  uint8_t len[4];
  if (!read_exact(fd, len, sizeof(len))) {
    return false;
  }
  const uint32_t size = uint32_t{len[0]} << 24 | len[1] << 16 | len[2] << 8 | len[3];
  if (size < 2 || size > protocol::max_frame_length) {
    std::fprintf(stderr, "Invalid frame length %u\n", size);
    return false;
  }
  frame.resize(size);
  return read_exact(fd, frame.data(), size);
}

hook_client::hook_client(std::string socket_path_, hook_events events_) :
  socket_path(std::move(socket_path_)), events(std::move(events_))
{
}

void hook_client::stop()
{
  std::lock_guard<std::mutex> lock(mutex);
  stopped = true;
  if (fd >= 0) {
    shutdown(fd, SHUT_RDWR);
  }
  wake.notify_all();
}

uint64_t hook_client::connection()
{
  std::lock_guard<std::mutex> lock(mutex);
  return serial;
}

bool hook_client::send_frame(uint64_t connection, const std::vector<uint8_t>& frame)
{
  std::lock_guard<std::mutex> lock(mutex);
  return fd >= 0 && connection == serial &&
         send(fd, frame.data(), frame.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(frame.size());
}

bool hook_client::send_register(uint64_t connection, const std::vector<uint8_t>& definition)
{
  return send_frame(connection, protocol::encode_register(e2sm_dapp_oid, definition));
}

bool hook_client::send_modify(uint64_t connection, uint16_t ran_function_id, const std::vector<uint8_t>& definition)
{
  return send_frame(connection, protocol::encode_modify(ran_function_id, definition));
}

bool hook_client::send_subscribe(uint64_t connection, uint8_t stream)
{
  return send_frame(connection, protocol::encode_subscribe(stream));
}

void hook_client::set_silence_limit(unsigned seconds)
{
  std::lock_guard<std::mutex> lock(mutex);
  silence_deadline.reset();
  if (seconds != 0) {
    silence_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  }
  if (fd >= 0) {
    const timeval limit{static_cast<time_t>(seconds), 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
  }
}

// Serves one connection until it ends. Returns true if the hook said Hello.
bool hook_client::serve(int conn)
{
  bool                 greeted = false;
  std::vector<uint8_t> frame;
  while (read_frame(conn, frame)) {
    protocol::reader r(frame);
    const uint8_t    version = r.u8();
    const uint8_t    type    = r.u8();
    // Hello is the first message and only the first.
    bool valid = version == protocol::version && greeted == (type != protocol::hello);

    if (valid && type == protocol::hello) {
      std::string   node  = r.str();
      const uint8_t e2_up = r.u8();
      valid               = r.complete();
      if (valid) {
        greeted = true;
        if (events.on_hello) {
          events.on_hello(std::move(node), e2_up != 0);
        }
      }
    } else if (valid && type == protocol::result) {
      const uint16_t id       = r.u16();
      const uint8_t  outcome  = r.u8();
      const uint16_t revision = r.u16();
      const uint8_t  reason   = r.u8();
      valid                   = r.complete() && outcome <= protocol::pending;
      if (valid && events.on_result) {
        events.on_result(id, outcome, revision, reason);
      }
    } else if (valid && type == protocol::resynced) {
      const uint16_t id       = r.u16();
      const uint16_t revision = r.u16();
      valid                   = r.complete();
      if (valid && events.on_resynced) {
        events.on_resynced(id, revision);
      }
    } else if (valid && type == protocol::lost) {
      valid = r.complete();
      if (valid && events.on_lost) {
        events.on_lost();
      }
    } else if (valid && type == protocol::data) {
      const uint8_t        stream  = r.u8();
      const uint32_t       seq     = r.u32();
      std::vector<uint8_t> payload = r.blob();
      valid                        = r.complete();
      if (valid && events.on_data) {
        events.on_data(stream, seq, std::move(payload));
      }
      std::lock_guard<std::mutex> lock(mutex);
      if (silence_deadline && std::chrono::steady_clock::now() >= *silence_deadline) {
        break;
      }
    } else {
      valid = false;
    }

    if (!valid) {
      std::fprintf(stderr, "Invalid message of type %u\n", type);
      break;
    }
  }
  return greeted;
}

void hook_client::run()
{
  sockaddr_un addr = {};
  addr.sun_family  = AF_UNIX;
  if (socket_path.empty() || socket_path.size() >= sizeof(addr.sun_path)) {
    std::fprintf(stderr, "Socket path \"%s\" is empty or too long\n", socket_path.c_str());
    return;
  }
  std::memcpy(addr.sun_path, socket_path.c_str(), socket_path.size());

  for (unsigned backoff = 1;; backoff = std::min(backoff * 2, 10U)) {
    const int conn = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (conn < 0 || connect(conn, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
      std::fprintf(stderr, "Failed to connect to %s: %s\n", socket_path.c_str(), std::strerror(errno));
    } else {
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (stopped) {
          close(conn);
          return;
        }
        fd = conn;
        ++serial;
        silence_deadline.reset();
      }
      if (serve(conn)) {
        backoff = 1;
      }
      {
        std::lock_guard<std::mutex> lock(mutex);
        fd = -1;
      }
      std::fprintf(stderr, "Connection to %s closed\n", socket_path.c_str());
      if (events.on_disconnected) {
        events.on_disconnected();
      }
    }
    if (conn >= 0) {
      close(conn);
    }
    std::unique_lock<std::mutex> lock(mutex);
    if (wake.wait_for(lock, std::chrono::seconds(backoff), [this] { return stopped; })) {
      return;
    }
  }
}
