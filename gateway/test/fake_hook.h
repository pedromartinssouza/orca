// DU side of the hook socket, with one running Gateway and its fake API server. The frames are written as raw bytes from
// the protocol table, so they do not depend on the Gateway's own protocol code.
#pragma once

#include "e2sm_dapp_definition.h"
#include "fake_inventory.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <string>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using bytes     = std::vector<uint8_t>;
using sys_clock = std::chrono::steady_clock;

#define CHECK(cond)                                                                                                    \
  do {                                                                                                                 \
    if (!(cond)) {                                                                                                     \
      std::fprintf(stderr, "%s:%d: %s: CHECK(%s) failed\n", __FILE__, __LINE__, __func__, #cond);                      \
      std::_Exit(1);                                                                                                   \
    }                                                                                                                  \
  } while (0)

static const char* gateway_path;
// If set, the stderr of the Gateway goes to this file.
static const char* gateway_log = nullptr;

inline const bytes hello         = {0, 0, 0, 7, 1, 1, 0, 2, 'd', 'u', 1};
inline const bytes confirmed     = {0, 0, 0, 8, 1, 5, 0, 255, 0, 0, 1, 0};
inline const bytes pending       = {0, 0, 0, 8, 1, 5, 0, 255, 2, 0, 0, 0};
inline const bytes ric_rejected  = {0, 0, 0, 8, 1, 5, 0, 255, 1, 0, 0, 1};
inline const bytes owned_by_peer = {0, 0, 0, 8, 1, 5, 0, 0, 1, 0, 0, 3};
inline const bytes resynced      = {0, 0, 0, 6, 1, 6, 0, 255, 0, 2};
inline const bytes lost          = {0, 0, 0, 2, 1, 7};

inline int start_gateway(const char* arg = nullptr)
{
  int pid = fork();
  if (pid == 0) {
    // A failed check must not leave a Gateway running.
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (gateway_log != nullptr && arg == nullptr) {
      dup2(open(gateway_log, O_WRONLY | O_CREAT | O_TRUNC, 0600), STDERR_FILENO);
    }
    execl(gateway_path, gateway_path, arg, nullptr);
    _exit(127);
  }
  return pid;
}

inline int exit_code(int pid)
{
  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

inline bool ready()
{
  return exit_code(start_gateway("--check-ready")) == 0;
}

// Waits for the state file to hold the expected state.
inline bool state_becomes(const std::string& expected)
{
  for (int i = 0; i != 100; ++i) {
    std::string state;
    std::ifstream("/tmp/gateway.state") >> state;
    if (state == expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

// DU side of the socket, with one running Gateway.
struct fake_hook {
  explicit fake_hook(bool run_gateway = true)
  {
    sockaddr_un addr = {};
    addr.sun_family  = AF_UNIX;
    std::strcpy(addr.sun_path, "/tmp/gateway_test.sock");
    unlink(addr.sun_path);
    listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    set_timeout(listener);
    CHECK(bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && listen(listener, 1) == 0);
    setenv("GATEWAY_E2_SOCKET", addr.sun_path, 1);
    mkdir("/tmp/gateway_test_e3", 0700);
    setenv("GATEWAY_E3_IPC_DIR", "/tmp/gateway_test_e3", 1);
    setenv("GATEWAY_API_SERVER", inventory.url().c_str(), 1);
    setenv("NODE_NAME", "node-a", 1);
    if (run_gateway) {
      pid = start_gateway();
    }
  }
  ~fake_hook()
  {
    if (pid > 0) {
      kill(pid, SIGKILL);
      waitpid(pid, nullptr, 0);
    }
    close(conn);
    close(listener);
  }

  // A read or accept that takes longer than any expected reaction of the Gateway fails.
  static void set_timeout(int fd, int seconds = 4)
  {
    timeval tv{seconds, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  }

  void accept_gateway()
  {
    close(conn);
    conn = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
    CHECK(conn >= 0);
    set_timeout(conn);
  }

  void send(const bytes& frame)
  {
    CHECK(::send(conn, frame.data(), frame.size(), MSG_NOSIGNAL) == ssize_t(frame.size()));
  }

  void expect(const bytes& frame)
  {
    bytes got(frame.size());
    CHECK(recv(conn, got.data(), got.size(), MSG_WAITALL) == ssize_t(got.size()));
    CHECK(got == frame);
  }

  bool closed_by_gateway()
  {
    uint8_t b;
    ssize_t n = recv(conn, &b, 1, 0);
    // The kernel reports a reset if the Gateway had unread data.
    return n == 0 || (n < 0 && errno == ECONNRESET);
  }

  // Accepts the Gateway, says Hello and expects its Register and Subscribe.
  void expect_registration(const std::vector<dapp_subscription>& dapps = {});

  fake_inventory inventory;
  int listener = -1;
  int conn     = -1;
  int pid      = -1;
};

inline bytes register_frame(const std::vector<dapp_subscription>& dapps = {})
{
  const std::string oid = "1.3.6.1.4.1.53148.1.1.255.3";
  const bytes       def = encode_e2sm_dapp_ran_function_definition(dapps);
  CHECK(!def.empty() && def.size() < 200);
  bytes f = {0, 0, 0, uint8_t(2 + 2 + oid.size() + 4 + def.size()), 1, 2, 0, uint8_t(oid.size())};
  for (char c : oid) {
    f.push_back(c);
  }
  f.resize(f.size() + 3);
  f.push_back(def.size());
  f.insert(f.end(), def.begin(), def.end());
  return f;
}

inline void fake_hook::expect_registration(const std::vector<dapp_subscription>& dapps)
{
  accept_gateway();
  send(hello);
  expect(register_frame(dapps));
  expect({0, 0, 0, 3, 1, 8, 1}); // Subscribe to the DU metrics
}
