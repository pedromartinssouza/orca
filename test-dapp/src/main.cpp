// Test dApp: sets up over E3 with the token ORCA mounted, subscribes to the DU metrics of the Gateway and logs them.

#include "du_metrics.h"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <libe3/libe3.hpp>
#include <libe3/logger.hpp>
#include <string>
#include <thread>
#include <unistd.h>

using namespace std::chrono_literals;

// E3 RAN function of the DU metrics in the Gateway, and its telemetry ID.
static constexpr uint32_t metrics_function  = 1;
static constexpr uint32_t metrics_telemetry = 1;

static void log_line(const std::string& line)
{
  const auto        now = std::chrono::system_clock::now();
  const std::time_t t   = std::chrono::system_clock::to_time_t(now);
  const auto        ms  = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
  std::tm           utc = {};
  gmtime_r(&t, &utc);
  char stamp[32];
  std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%S", &utc);
  std::fprintf(stderr, "%s.%03dZ %s\n", stamp, static_cast<int>(ms), line.c_str());
}

static std::string env(const char* name, const char* fallback)
{
  const char* value = std::getenv(name);
  return value != nullptr && *value != '\0' ? value : fallback;
}

// PID 1 of a container has no default action for SIGTERM. The Gateway notices the end by the missing heartbeats.
static void handle_termination(int)
{
  _exit(0);
}

// Runs one E3 session until the RAN releases it. Returns false if the setup failed.
static bool run_session(bool posix, const std::string& ipc_dir, const std::string& token)
{
  libe3::E3Config c;
  c.role                = libe3::E3Role::DAPP;
  c.link_layer          = posix ? libe3::E3LinkLayer::POSIX : libe3::E3LinkLayer::ZMQ;
  // POSIX has one socket for everything and ignores the other two endpoints.
  c.setup_endpoint      = "ipc://" + ipc_dir + (posix ? "/e3" : "/setup");
  c.subscriber_endpoint = "ipc://" + ipc_dir + "/dapp_socket";
  c.publisher_endpoint  = "ipc://" + ipc_dir + "/e3_socket";
  c.dapp_name           = "orca-test-dapp";
  c.dapp_version        = "0.1.0";
  c.vendor              = "orca";
  c.auth_token          = token;
  c.heartbeat_period    = 1s; // the Gateway ends the session after 3 s without one
  c.reconnect_interval_ms = 0; // main() sets up again, with a fresh token
  c.log_level           = 2;

  unsigned long  seq = 0; // counts the indications of this session
  libe3::E3Agent agent(c);
  agent.set_indication_handler([&seq](const libe3::IndicationMessage& m) {
    const auto metrics = decode_du_metrics(m.protocol_data);
    if (!metrics) {
      log_line("indication invalid size=" + std::to_string(m.protocol_data.size()));
      return;
    }
    // The DU runs on the same node, so both times come from the same clock.
    const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch());
    log_line("indication seq=" + std::to_string(++seq) + " pci=" + std::to_string(metrics->pci) +
             " ues=" + std::to_string(metrics->ues) + " dl_kbps=" + std::to_string(metrics->dl_kbps) +
             " age_us=" + std::to_string(now.count() - static_cast<int64_t>(metrics->time_us)));
  });
  if (agent.start() != libe3::ErrorCode::SUCCESS || agent.wait_for_setup(5s) != libe3::ErrorCode::SUCCESS) {
    return false;
  }
  log_line("setup dapp=" + std::to_string(agent.dapp_id().value_or(0)));

  // Repeats every 500 ms a subscription that got no answer. The first one is lost if the ZMQ sockets of a restarted
  // Gateway are not connected yet. The RAN accepts one that it already has.
  for (int i = 0; agent.dapp_id(); ++i) {
    if (i % 5 == 0 && agent.subscribed_ran_functions().empty()) {
      agent.subscribe(metrics_function, {metrics_telemetry}, {});
    }
    std::this_thread::sleep_for(100ms);
  }
  log_line("released");
  return true;
}

int main()
{
  std::signal(SIGTERM, handle_termination);
  std::signal(SIGINT, handle_termination);
  // By default libe3 logs to a file in /tmp.
  libe3::Logger::instance().set_callback([](libe3::LogLevel, const std::string& component, const std::string& message) {
    log_line("libe3 " + component + ": " + message);
  });

  const std::string ipc_dir    = env("E3_IPC_DIR", "/var/run/orca/e3-ipc");
  const std::string link       = env("E3_LINK", "zmq");
  if (link != "zmq" && link != "posix") {
    log_line("E3_LINK must be zmq or posix");
    return 2;
  }
  const std::string token_file = env("E3_TOKEN_FILE", "/var/run/orca/e3/token");
  for (auto backoff = 500ms;; backoff = std::min(backoff * 2, std::chrono::milliseconds(5s))) {
    std::string token;
    std::ifstream(token_file) >> token;
    if (token.empty()) {
      log_line("no token in " + token_file);
    } else if (run_session(link == "posix", ipc_dir, token)) {
      backoff = 250ms; // set up again after 250 ms, then 500 ms
    } else {
      log_line("setup failed");
    }
    std::this_thread::sleep_for(backoff);
  }
}
