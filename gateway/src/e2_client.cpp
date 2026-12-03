#include "e2_client.h"
#include "e2sm_dapp_definition.h"
#include "protocol.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void set_state(const std::string& state)
{
  // The rename keeps the readiness probe from reading a half-written file.
  const std::string tmp = std::string(state_file) + ".tmp";
  std::ofstream     file(tmp);
  file << state << '\n';
  file.close();
  if (!file || std::rename(tmp.c_str(), state_file) != 0) {
    std::fprintf(stderr, "Failed to write %s: %s\n", state_file, std::strerror(errno));
    // A stale state must not keep the Gateway ready.
    unlink(state_file);
  }
}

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

static const char* reason_name(uint8_t outcome, uint8_t reason)
{
  static const char* const pending_reasons[]  = {"e2_down", "time_to_wait"};
  static const char* const rejected_reasons[] = {"not_allowed", "ric_rejected", "ric_failure", "bad_request"};
  if (outcome == protocol::pending && reason < 2) {
    return pending_reasons[reason];
  }
  if (outcome == protocol::rejected && reason < 4) {
    return rejected_reasons[reason];
  }
  return "none";
}

// Serves one connection until it ends. Returns true if the hook said Hello.
static bool serve(int fd, const std::vector<uint8_t>& definition)
{
  const std::vector<uint8_t> reg = protocol::encode_register(e2sm_dapp_oid, definition);
  auto                       send_register = [&]() {
    return send(fd, reg.data(), reg.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(reg.size());
  };

  // Ends the connection after the given silence. 0 waits forever.
  auto set_silence_limit = [&](time_t seconds) {
    const timeval limit{seconds, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
  };

  bool                 greeted = false;
  bool                 on_ric  = false;
  std::vector<uint8_t> frame;
  while (read_frame(fd, frame)) {
    protocol::reader r(frame);
    const uint8_t    version = r.u8();
    const uint8_t    type    = r.u8();
    // Hello is the first message and only the first.
    bool valid = version == protocol::version && greeted == (type != protocol::hello);

    if (valid && type == protocol::hello) {
      const std::string node  = r.str();
      const uint8_t     e2_up = r.u8();
      valid                   = r.complete();
      if (valid) {
        greeted = true;
        std::fprintf(stderr, "Hello from E2 Node %s, E2 %s\n", node.c_str(), e2_up ? "up" : "down");
        if (!send_register()) {
          return greeted;
        }
      }
    } else if (valid && type == protocol::result) {
      const uint16_t id       = r.u16();
      const uint8_t  outcome  = r.u8();
      const uint16_t revision = r.u16();
      const uint8_t  reason   = r.u8();
      valid                   = r.complete() && outcome <= protocol::pending;
      if (valid) {
        static const char* const states[] = {"confirmed", "rejected", "pending"};
        std::fprintf(stderr,
                     "Result: RAN Function %u %s, revision %u, reason %s\n",
                     id,
                     states[outcome],
                     revision,
                     reason_name(outcome, reason));
        set_state(states[outcome]);
        on_ric = outcome == protocol::confirmed;
        // The hook does not retry after the RIC rejects the RAN Function, but it does when a new connection registers it.
        // Any better news during the wait keeps this connection.
        set_silence_limit(outcome == protocol::rejected && id != 0 ? 10 : 0);
        // ID 0 means the hook did not take the registration, for example because the Gateway this one replaces is still
        // connected. The retry must come within the 3 s grace time that starts when that Gateway disconnects.
        if (outcome == protocol::rejected && id == 0) {
          sleep(1);
          if (!send_register()) {
            return greeted;
          }
        }
      }
    } else if (valid && type == protocol::resynced) {
      const uint16_t id       = r.u16();
      const uint16_t revision = r.u16();
      valid                   = r.complete();
      if (valid) {
        std::fprintf(stderr, "Resynced: RAN Function %u, revision %u\n", id, revision);
        set_state("confirmed");
        on_ric = true;
        set_silence_limit(0);
      }
    } else if (valid && type == protocol::lost) {
      valid = r.complete();
      if (valid) {
        std::fprintf(stderr, "Lost: E2 is down\n");
        // The hook adds the RAN Function to the next E2 Setup.
        if (on_ric) {
          set_state("pending");
          on_ric = false;
        }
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

void run_e2_client(const std::string& socket_path, const std::vector<uint8_t>& definition)
{
  sockaddr_un addr = {};
  addr.sun_family  = AF_UNIX;
  if (socket_path.empty() || socket_path.size() >= sizeof(addr.sun_path)) {
    std::fprintf(stderr, "Socket path \"%s\" is empty or too long\n", socket_path.c_str());
    return;
  }
  std::memcpy(addr.sun_path, socket_path.c_str(), socket_path.size());

  set_state("disconnected");
  for (unsigned backoff = 1;; backoff = std::min(backoff * 2, 10U)) {
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
      std::fprintf(stderr, "Failed to connect to %s: %s\n", socket_path.c_str(), std::strerror(errno));
    } else {
      if (serve(fd, definition)) {
        backoff = 1;
      }
      set_state("disconnected");
      std::fprintf(stderr, "Connection to %s closed\n", socket_path.c_str());
    }
    if (fd >= 0) {
      close(fd);
    }
    sleep(backoff);
  }
}
