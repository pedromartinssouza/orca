#include "e2sm_dapp_definition.h"
#include "hook_client.h"
#include "protocol.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>

// Registration state of the running Gateway, read by "gateway --check-ready".
static constexpr char state_file[] = "/tmp/gateway.state";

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

// Exits without Deregister: the DU withdraws the RAN Function only if no Gateway reconnects within its grace time, so a
// Gateway restart is not visible to the Near-RT RIC. The kernel closes the socket.
static void handle_termination(int)
{
  unlink(state_file);
  _exit(0);
}

static bool is_ready()
{
  std::string state;
  std::ifstream(state_file) >> state;
  return state == "confirmed" || state == "pending";
}

int main(int argc, char** argv)
{
  if (argc == 2 && std::string(argv[1]) == "--check-ready") {
    return is_ready() ? 0 : 1;
  }
  if (argc != 1) {
    std::fprintf(stderr, "Usage: %s [--check-ready]\n", argv[0]);
    return 2;
  }

  std::signal(SIGTERM, handle_termination);
  std::signal(SIGINT, handle_termination);

  const char* node   = std::getenv("NODE_NAME");
  const char* socket = std::getenv("GATEWAY_E2_SOCKET");
  std::fprintf(stderr, "Gateway starting on node %s\n", node != nullptr ? node : "(unknown)");

  // ponytail: the dApp list stays empty until the decision core feeds it.
  const std::vector<uint8_t> definition = encode_e2sm_dapp_ran_function_definition({});
  if (definition.empty()) {
    std::fprintf(stderr, "Failed to encode the E2SM-DAPP RAN Function Definition\n");
    return 1;
  }

  hook_client* hook = nullptr;
  bool         on_ric = false;
  hook_events  events;
  events.on_hello = [&](std::string node, bool e2_up) {
    std::fprintf(stderr, "Hello from E2 Node %s, E2 %s\n", node.c_str(), e2_up ? "up" : "down");
    hook->send_register(definition);
  };
  events.on_result = [&](uint16_t id, uint8_t outcome, uint16_t revision, uint8_t reason) {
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
    hook->set_silence_limit(outcome == protocol::rejected && id != 0 ? 10 : 0);
    // ID 0 means the hook did not take the registration, for example because the Gateway this one replaces is still
    // connected. The retry must come within the 3 s grace time that starts when that Gateway disconnects.
    if (outcome == protocol::rejected && id == 0) {
      sleep(1);
      hook->send_register(definition);
    }
  };
  events.on_resynced = [&](uint16_t id, uint16_t revision) {
    std::fprintf(stderr, "Resynced: RAN Function %u, revision %u\n", id, revision);
    set_state("confirmed");
    on_ric = true;
    hook->set_silence_limit(0);
  };
  events.on_lost = [&] {
    std::fprintf(stderr, "Lost: E2 is down\n");
    // The hook adds the RAN Function to the next E2 Setup.
    if (on_ric) {
      set_state("pending");
      on_ric = false;
    }
  };
  events.on_disconnected = [&] {
    on_ric = false;
    set_state("disconnected");
  };

  hook_client client(socket != nullptr ? socket : "/var/run/orca/e2/du.sock", std::move(events));
  hook = &client;
  set_state("disconnected");
  client.run();
  return 1;
}
