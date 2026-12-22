#include "e2_client.h"
#include "e2sm_dapp_definition.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unistd.h>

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

  const std::vector<uint8_t> definition = encode_e2sm_dapp_ran_function_definition();
  if (definition.empty()) {
    std::fprintf(stderr, "Failed to encode the E2SM-DAPP RAN Function Definition\n");
    return 1;
  }
  run_e2_client(socket != nullptr ? socket : "/var/run/orca/e2/du.sock", definition);
  return 1;
}
