#include "core.h"
#include "e2sm_dapp_definition.h"
#include "e3_server.h"
#include "hook_client.h"
#include "kube.h"
#include "protocol.h"
#include "sha256.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>

// Registration state of the running Gateway, read by "gateway --check-ready".
static constexpr char state_file[] = "/tmp/gateway.state";

// UID and GID of the Gateway container, as in the Dockerfile and in ORCA.
static constexpr uid_t gateway_uid = 65532;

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

namespace {

// Applies the events of the hook, the inventory and the dApps to the core, one at a time, and carries out its actions.
// Every method except validate and post runs on the thread of run().
class event_loop
{
public:
  event_loop(kube_inventory& kube_, std::chrono::milliseconds heartbeat_timeout_) :
    kube(kube_), heartbeat_timeout(heartbeat_timeout_)
  {
  }

  hook_client* hook = nullptr;
  e3_server*   e3   = nullptr;

  void post(std::function<void()> event)
  {
    std::lock_guard<std::mutex> lock(queue_mutex);
    queue.push_back(std::move(event));
    wake.notify_one();
  }

  [[noreturn]] void run()
  {
    for (;;) {
      std::function<void()> event;
      {
        std::unique_lock<std::mutex> lock(queue_mutex);
        auto                         some = [this] { return !queue.empty(); };
        // Setups expire in order, because all wait equally long.
        std::optional<clock::time_point> until = api_busy ? std::nullopt : reread_at;
        if (!expiries.empty() && (!until || expiries.front().first < *until)) {
          until = expiries.front().first;
        }
        if (until) {
          wake.wait_until(lock, *until, some);
        } else {
          wake.wait(lock, some);
        }
        if (!queue.empty()) {
          event = std::move(queue.front());
          queue.pop_front();
        }
      }
      if (event) {
        event();
      }
      if (!expiries.empty() && clock::now() >= expiries.front().first) {
        const uint64_t setup = expiries.front().second;
        expiries.pop_front();
        apply(&core::on_setup_expired, setup);
      }
      call_api();
    }
  }

  // Thread-safe: libe3 waits for the answer.
  std::optional<uint32_t> validate(const std::string& token, int64_t& generation)
  {
    const std::string           hash = sha256_hex(token);
    std::lock_guard<std::mutex> lock(core_mutex);
    return state.validate_setup(hash, generation);
  }

  // Passes an event to the core.
  template <typename... Params, typename... Args>
  void apply(actions (core::*event)(Params...), Args... args)
  {
    actions a;
    {
      std::lock_guard<std::mutex> lock(core_mutex);
      a = (state.*event)(std::move(args)...);
    }
    carry_out(a);
  }

  void on_inventory(std::optional<inventory_snapshot> i)
  {
    // A read that is still running may return something older.
    reread_at.reset();
    reading = false;
    next_write.reset();
    inventory = std::move(i);
    actions a;
    {
      std::lock_guard<std::mutex> lock(core_mutex);
      if (inventory) {
        a = state.on_inventory(inventory->spec, inventory->status, inventory->resource_version);
      } else {
        a = state.on_inventory({}, {}, "");
      }
      if (inventory && !started) {
        // Nothing is registered yet, so the actions of both add up to those of the second.
        started = true;
        a       = state.on_started();
      }
    }
    carry_out(a);
    if (!a.write) {
      if (started) {
        // The status already says what the core says.
        reset_done = true;
        update_state();
      }
      write_node_id();
    }
  }

  void on_hello(std::string node, uint64_t connection_)
  {
    e2_node_id = std::move(node);
    connection = connection_;
    apply(&core::on_hook_connected);
    hook->send_subscribe(connection, protocol::du_metrics_stream);
    write_node_id();
  }

  void set_hook_state(std::string s)
  {
    hook_state = std::move(s);
    update_state();
  }

private:
  using clock = std::chrono::steady_clock;

  struct pending_write {
    status_write status;
    bool         from_core; // false if it only adds e2NodeId
  };

  void carry_out(const actions& a)
  {
    for (const auto& line : a.log) {
      log_line(line);
    }
    if (a.register_definition) {
      hook->send_register(connection, *a.register_definition);
    }
    if (a.modify_definition) {
      hook->send_modify(connection, e2sm_dapp_ran_function_id, *a.modify_definition);
    }
    for (uint32_t id : a.release_dapps) {
      e3->release(id);
    }
    if (a.expire_setup) {
      expiries.emplace_back(clock::now() + heartbeat_timeout, *a.expire_setup);
    }
    if (a.write) {
      next_write = pending_write{*a.write, true};
    }
  }

  // Starts the next call to the API server, if one is due and none runs. Calls run on their own thread, one at a time,
  // because a hung API server must not delay a withdrawal.
  void call_api()
  {
    if (api_busy) {
      return;
    }
    if (reread_at) {
      if (clock::now() < *reread_at) {
        return;
      }
      reread_at.reset();
      api_busy = true;
      reading  = true;
      std::thread([this] { post([this, i = kube.get()] { on_read(i); }); }).detach();
    } else if (next_write) {
      api_busy = true;
      std::thread([this, w = std::move(*next_write), node = e2_node_id] {
        const write_result r = kube.patch_status(w.status, node.empty() ? std::nullopt : std::optional<std::string>(node));
        post([this, w, r] { on_written(w, r); });
      }).detach();
      next_write.reset();
    }
  }

  void on_written(const pending_write& w, write_result result)
  {
    api_busy = false;
    if (result == write_result::ok) {
      for (const auto& line : w.status.log) {
        log_line(line);
      }
      if (w.from_core) {
        reset_done = true;
        update_state();
        write_node_id(); // the Hello may have come after this write started
      }
      return;
    }
    // The core takes its writes for done, so it must see the real status to repeat them.
    next_write.reset();
    reread_at = clock::now() + std::chrono::seconds(result == write_result::conflict ? 0 : 1);
  }

  void on_read(const std::optional<inventory_snapshot>& i)
  {
    api_busy = false;
    if (!reading) {
      return; // the watch was faster
    }
    reading = false;
    if (i) {
      on_inventory(i);
    } else {
      reread_at = clock::now() + std::chrono::seconds(1);
    }
  }

  // Writes status.e2NodeId if it is the only thing that differs. The entries are the ones just read, unchanged. Any
  // other write carries the ID too, and the change it causes leads back here.
  void write_node_id()
  {
    if (!api_busy && !reread_at && !next_write && inventory && !e2_node_id.empty() &&
        inventory->e2_node_id != e2_node_id) {
      next_write = pending_write{{inventory->status, inventory->resource_version, {}}, false};
    }
  }

  // Rule 5: not ready until the status of the previous Gateway is reset.
  void update_state() { set_state(reset_done ? hook_state : "resetting"); }

  kube_inventory&                         kube;
  const std::chrono::milliseconds         heartbeat_timeout;
  std::mutex                              queue_mutex;
  std::condition_variable                 wake;
  std::deque<std::function<void()>>       queue;
  std::mutex                              core_mutex;
  core                                    state;
  std::optional<inventory_snapshot>       inventory; // as last read
  std::optional<clock::time_point>        reread_at; // set after a failed write
  std::string                             e2_node_id;
  uint64_t                                connection = 0; // hook connection the core knows of
  std::string                             hook_state = "disconnected";
  bool                                    started    = false;
  bool                                    reset_done = false;
  bool                                    api_busy   = false; // a call to the API server runs
  bool                                    reading    = false; // that call reads the inventory, and its answer counts
  std::optional<pending_write>            next_write;         // the latest one replaces those that did not start
  std::deque<std::pair<clock::time_point, uint64_t>> expiries; // for core::on_setup_expired
};

} // namespace

int main(int argc, char** argv)
{
  if (argc == 2 && std::string(argv[1]) == "--check-ready") {
    return is_ready() ? 0 : 1;
  }
  const std::string ipc_dir = env("GATEWAY_E3_IPC_DIR", "/var/run/orca/e3-ipc");
  if (argc == 2 && std::string(argv[1]) == "--prepare-ipc-dir") {
    // The init container runs this as root: the kubelet creates the hostPath directory for root only.
    if (chown(ipc_dir.c_str(), gateway_uid, gateway_uid) != 0) {
      std::fprintf(stderr, "Failed to change the owner of %s: %s\n", ipc_dir.c_str(), std::strerror(errno));
      return 1;
    }
    return 0;
  }
  if (argc != 1) {
    std::fprintf(stderr, "Usage: %s [--check-ready | --prepare-ipc-dir]\n", argv[0]);
    return 2;
  }

  std::signal(SIGTERM, handle_termination);
  std::signal(SIGINT, handle_termination);

  const std::string node = env("NODE_NAME", "");
  if (node.empty()) {
    std::fprintf(stderr, "NODE_NAME is not set\n");
    return 1;
  }
  const int heartbeat_timeout_ms = std::atoi(env("GATEWAY_HEARTBEAT_TIMEOUT_MS", "3000").c_str());
  if (heartbeat_timeout_ms <= 0) {
    std::fprintf(stderr, "GATEWAY_HEARTBEAT_TIMEOUT_MS is not a positive number\n");
    return 1;
  }
  const std::string link = env("GATEWAY_E3_LINK", "zmq");
  if (link != "zmq" && link != "posix") {
    std::fprintf(stderr, "GATEWAY_E3_LINK must be zmq or posix\n");
    return 1;
  }
  std::fprintf(stderr, "Gateway starting on node %s, E3 link %s\n", node.c_str(), link.c_str());
  set_state("disconnected");

  static const std::string account = "/var/run/secrets/kubernetes.io/serviceaccount";
  kube_inventory kube(env("GATEWAY_API_SERVER", "https://kubernetes.default.svc"), account + "/token", account + "/ca.crt", node);
  event_loop     loop(kube, std::chrono::milliseconds(heartbeat_timeout_ms));

  // Generation the validator accepted each dApp under. Only the setup thread of libe3 uses it.
  std::map<uint32_t, int64_t> generations;
  e3_server                   e3(
      link == "posix" ? libe3::E3LinkLayer::POSIX : libe3::E3LinkLayer::ZMQ,
      ipc_dir,
      std::chrono::milliseconds(heartbeat_timeout_ms),
      [&](const std::string& token) {
        int64_t    generation = 0;
        const auto id         = loop.validate(token, generation);
        if (id) {
          generations[*id] = generation;
        } else {
          log_line("event=setup_rejected dapp=unknown");
        }
        return id;
      },
      [&](libe3::DAppEvent event, uint32_t id, uint32_t fn) {
        switch (event) {
          case libe3::DAppEvent::REGISTERED:
            loop.post([&loop, id, g = generations[id]] { loop.apply(&core::on_setup_accepted, id, g); });
            break;
          case libe3::DAppEvent::SUBSCRIBED:
            loop.post([&loop, id, fn] { loop.apply(&core::on_subscribed, id, fn); });
            break;
          case libe3::DAppEvent::UNSUBSCRIBED:
            loop.post([&loop, id, fn] { loop.apply(&core::on_unsubscribed, id, fn); });
            break;
          case libe3::DAppEvent::RELEASED:
          case libe3::DAppEvent::TIMED_OUT:
            loop.post([&loop, id, late = event == libe3::DAppEvent::TIMED_OUT] {
              loop.apply(&core::on_gone, id, late);
            });
            break;
        }
      });

  hook_client* hook   = nullptr;
  bool         on_ric = false; // only the hook thread uses it
  hook_events  events;
  events.on_hello = [&](std::string e2_node, bool e2_up) {
    std::fprintf(stderr, "Hello from E2 Node %s, E2 %s\n", e2_node.c_str(), e2_up ? "up" : "down");
    loop.post([&loop, e2_node, c = hook->connection()] { loop.on_hello(e2_node, c); });
  };
  events.on_result = [&](uint16_t id, uint8_t outcome, uint16_t revision, uint8_t reason) {
    static const char* const states[] = {"confirmed", "rejected", "pending"};
    std::fprintf(stderr,
                 "Result: RAN Function %u %s, revision %u, reason %s\n",
                 id,
                 states[outcome],
                 revision,
                 reason_name(outcome, reason));
    on_ric = outcome == protocol::confirmed;
    loop.post([&loop, s = states[outcome]] { loop.set_hook_state(s); });
    // The hook does not retry after the RIC rejects the RAN Function, but it does when a new connection registers it.
    // Any better news during the wait keeps this connection.
    hook->set_silence_limit(outcome == protocol::rejected && id != 0 ? 10 : 0);
    // ID 0 means the hook did not take the registration, for example because the Gateway this one replaces is still
    // connected. The retry must come within the 3 s grace time that starts when that Gateway disconnects. The core keeps
    // waiting for the Result meanwhile, so it sends no Modify for a RAN Function the hook does not have.
    if (outcome == protocol::rejected && id == 0) {
      sleep(1);
      loop.post([&loop] { loop.apply(&core::on_hook_connected); });
    } else {
      loop.post([&loop, outcome, revision] { loop.apply(&core::on_result, outcome, revision); });
    }
  };
  events.on_resynced = [&](uint16_t id, uint16_t revision) {
    std::fprintf(stderr, "Resynced: RAN Function %u, revision %u\n", id, revision);
    on_ric = true;
    hook->set_silence_limit(0);
    loop.post([&loop, revision] {
      loop.set_hook_state("confirmed");
      loop.apply(&core::on_resynced, revision);
    });
  };
  events.on_lost = [&] {
    std::fprintf(stderr, "Lost: E2 is down\n");
    // The hook adds the RAN Function to the next E2 Setup.
    if (on_ric) {
      loop.post([&loop] { loop.set_hook_state("pending"); });
      on_ric = false;
    }
    loop.post([&loop] { loop.apply(&core::on_lost); });
  };
  events.on_data = [&](uint8_t stream, uint32_t, std::vector<uint8_t> payload) {
    if (stream == protocol::du_metrics_stream) {
      e3.publish_du_metrics(payload);
    }
  };
  events.on_disconnected = [&] {
    on_ric = false;
    loop.post([&loop] {
      loop.set_hook_state("disconnected");
      loop.apply(&core::on_hook_disconnected);
    });
  };
  hook_client client(env("GATEWAY_E2_SOCKET", "/var/run/orca/e2/du.sock"), std::move(events));
  hook      = &client;
  loop.hook = &client;
  loop.e3   = &e3;

  if (!e3.start()) {
    return 1;
  }
  std::thread([&] {
    client.run(); // returns only if the socket path is invalid
    unlink(state_file);
    _exit(1);
  }).detach();
  std::atomic<bool> never{false};
  std::thread([&] {
    kube.watch([&](std::optional<inventory_snapshot> i) { loop.post([&loop, i] { loop.on_inventory(i); }); }, never);
  }).detach();
  loop.run();
}
