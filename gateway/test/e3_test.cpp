// Tests of the gateway binary as a whole: libe3 dApp agents in this process, a fake DU hook and a fake API server.
// Separate from gateway_test because that one links the plain E2SM-DAPP decoder, whose ASN.1 runtime clashes with the
// one in libe3.

#include "fake_hook.h"

#include <atomic>
#include <libe3/libe3.hpp>
#include <memory>
#include <mutex>

using namespace std::chrono_literals;
using json = nlohmann::json;

// SHA-256 of "tok" and "tok2".
static const char tok_hash[]  = "1a7674eb4ee78df7e1ac439a93c3fa8e3c945784d4dec9fd8e3011738b2f1d62";
static const char tok2_hash[] = "8690c3af015e6294ff67fcfd334f181a4704b579e9b2bce79ec9716ac62da2d6";

// The link under test. The Gateway inherits the variable.
static const bool posix = std::getenv("GATEWAY_E3_LINK") && std::strcmp(std::getenv("GATEWAY_E3_LINK"), "posix") == 0;

static json spec(uint32_t id, const char* hash, int64_t generation = 1)
{
  return json::array({{{"dappId", id}, {"tokenHash", hash}, {"generation", generation}}});
}

static bytes modify_frame(const std::vector<dapp_subscription>& dapps)
{
  const bytes def = encode_e2sm_dapp_ran_function_definition(dapps);
  bytes       f   = {0, 0, 0, uint8_t(8 + def.size()), 1, 3, 0, 255, 0, 0, 0, uint8_t(def.size())};
  for (uint8_t b : def) {
    f.push_back(b);
  }
  return f;
}

static bytes confirmed_at(uint8_t revision)
{
  return {0, 0, 0, 8, 1, 5, 0, 255, 0, 0, revision, 0};
}

template <typename Pred>
static bool eventually(Pred pred, std::chrono::milliseconds limit = 5s)
{
  for (const auto end = sys_clock::now() + limit; sys_clock::now() < end;) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(10ms);
  }
  return pred();
}

struct dapp {
  // Sets up with the token. A rejected dApp starts over, like a real one.
  explicit dapp(const std::string&        token,
                std::chrono::milliseconds limit            = 5s,
                std::chrono::milliseconds heartbeat_period = 100ms)
  {
    const auto end = sys_clock::now() + limit;
    do {
      libe3::E3Config c;
      c.role                = libe3::E3Role::DAPP;
      c.link_layer          = posix ? libe3::E3LinkLayer::POSIX : libe3::E3LinkLayer::ZMQ;
      c.setup_endpoint      = posix ? "ipc:///tmp/gateway_test_e3/e3" : "ipc:///tmp/gateway_test_e3/setup";
      c.subscriber_endpoint = "ipc:///tmp/gateway_test_e3/dapp_socket";
      c.publisher_endpoint  = "ipc:///tmp/gateway_test_e3/e3_socket";
      c.dapp_name           = "secret-name";
      c.dapp_version        = "1.0.0";
      c.vendor              = "test";
      c.auth_token          = token;
      c.heartbeat_period    = heartbeat_period;
      c.reconnect_interval_ms = 0; // the tests decide when a dApp sets up again
      c.log_level           = 0;
      agent                 = std::make_unique<libe3::E3Agent>(c);
      agent->set_indication_handler([this](const libe3::IndicationMessage& m) {
        std::lock_guard<std::mutex> lock(mutex);
        indication = m;
      });
      CHECK(agent->start() == libe3::ErrorCode::SUCCESS);
      last = agent->wait_for_setup(2s);
    } while (last != libe3::ErrorCode::SUCCESS && sys_clock::now() < end);
  }
  bool is_setup() const { return agent->dapp_id().has_value(); }
  void subscribe() { CHECK(agent->subscribe(1, {1}, {}) == libe3::ErrorCode::SUCCESS); }

  std::mutex                      mutex;
  libe3::IndicationMessage        indication;
  libe3::ErrorCode                last;
  std::unique_ptr<libe3::E3Agent> agent; // last: its threads use the others
};

// A Gateway whose Register was confirmed, with dApp 5 (token "tok") in the spec.
struct fixture {
  fixture()
  {
    hook.inventory.set_spec(spec(5, tok_hash));
    hook.expect_registration();
    hook.send(confirmed_at(1));
    CHECK(state_becomes("confirmed"));
  }
  // Sets up a dApp and advertises it at revision 2.
  std::unique_ptr<dapp> advertise()
  {
    auto d = std::make_unique<dapp>("tok");
    CHECK(d->is_setup() && *d->agent->dapp_id() == 5);
    d->subscribe();
    hook.expect(modify_frame({{5, {1}}}));
    hook.send(confirmed_at(2));
    CHECK(hook.inventory.status_becomes(5, 1, true, true));
    return d;
  }
  // True if the Gateway sends nothing for a while.
  bool quiet(std::chrono::milliseconds time)
  {
    const auto end = sys_clock::now() + time;
    uint8_t    b;
    while (sys_clock::now() < end) {
      if (recv(hook.conn, &b, 1, MSG_DONTWAIT) >= 0) {
        return false;
      }
      std::this_thread::sleep_for(10ms);
    }
    return true;
  }
  fake_hook hook;
};

static void valid_token_is_advertised()
{
  fixture f;
  auto    d = std::make_unique<dapp>("tok");
  CHECK(d->is_setup() && *d->agent->dapp_id() == 5);
  CHECK(f.hook.inventory.status_becomes(5, 1, true, false));
  d->subscribe();
  f.hook.expect(modify_frame({{5, {1}}}));
  f.hook.send(confirmed_at(2));
  CHECK(f.hook.inventory.status_becomes(5, 1, true, true));
}

static void wrong_token_rejected()
{
  fixture f;
  CHECK(f.hook.inventory.status_becomes(5, 1, false, false));
  dapp d("bad", 0ms);
  CHECK(!d.is_setup() && d.last == libe3::ErrorCode::CONNECTION_FAILED);
  CHECK(f.quiet(500ms));
  CHECK(f.hook.inventory.status_becomes(5, 1, false, false));
}

static void du_metrics_reach_dapp()
{
  fixture f;
  auto    d = f.advertise();
  // The first messages may precede the ZeroMQ subscription.
  CHECK(eventually([&] {
    f.hook.send({0, 0, 0, 14, 1, 9, 1, 0, 0, 0, 0, 0, 0, 0, 3, 1, 0, 200});
    std::this_thread::sleep_for(50ms);
    std::lock_guard<std::mutex> lock(d->mutex);
    return d->indication.protocol_data == bytes{1, 0, 200};
  }));
  CHECK(d->indication.ran_function_identifier == 1);
}

static void dapp_killed_is_withdrawn()
{
  setenv("GATEWAY_HEARTBEAT_TIMEOUT_MS", "500", 1);
  gateway_log = "/tmp/gateway_e3_test.log";
  fixture f;
  gateway_log = nullptr;
  unsetenv("GATEWAY_HEARTBEAT_TIMEOUT_MS");
  auto       d     = f.advertise();
  const auto start = sys_clock::now();
  d.reset(); // sends no release
  f.hook.expect(modify_frame({}));
  CHECK(sys_clock::now() - start < 1500ms);
  f.hook.send(confirmed_at(3));
  CHECK(f.hook.inventory.status_becomes(5, 1, false, false));
  // The warnings of libe3 reach the pod log.
  std::ifstream     file("/tmp/gateway_e3_test.log");
  const std::string log((std::istreambuf_iterator<char>(file)), {});
  CHECK(log.find("event=dapp_lost dapp=5") != std::string::npos);
  CHECK(posix || log.find("missed its heartbeat deadline") != std::string::npos);
}

// A dApp that hangs keeps its connection open.
static void silent_dapp_is_withdrawn()
{
  setenv("GATEWAY_HEARTBEAT_TIMEOUT_MS", "1000", 1);
  fixture f;
  unsetenv("GATEWAY_HEARTBEAT_TIMEOUT_MS");
  dapp d("tok", 5s, 0ms);
  CHECK(d.is_setup());
  d.subscribe();
  f.hook.expect(modify_frame({{5, {1}}}));
  f.hook.send(confirmed_at(2));
  const auto start = sys_clock::now();
  f.hook.expect(modify_frame({}));
  CHECK(sys_clock::now() - start < 2s);
}

// POSIX: the withdrawal does not wait for the heartbeat timeout of 3 s.
static void closed_connection_is_withdrawn_at_once()
{
  fixture    f;
  auto       d     = f.advertise();
  const auto start = sys_clock::now();
  d.reset(); // sends no release
  f.hook.expect(modify_frame({}));
  CHECK(sys_clock::now() - start < 500ms);
}

// POSIX: the dApp comes back while its withdrawal is still on its way to the RIC.
static void restarted_dapp_is_advertised_again()
{
  fixture f;
  auto    d = f.advertise();
  d.reset();
  f.hook.expect(modify_frame({}));
  d = std::make_unique<dapp>("tok");
  CHECK(d->is_setup() && *d->agent->dapp_id() == 5);
  d->subscribe();
  f.hook.send(confirmed_at(3));
  f.hook.expect(modify_frame({{5, {1}}}));
  f.hook.send(confirmed_at(4));
  CHECK(f.hook.inventory.status_becomes(5, 1, true, true));
}

static void unknown_link_is_refused()
{
  // grep succeeds only if the Gateway says why it stopped.
  CHECK(std::system(("GATEWAY_E3_LINK=tcp NODE_NAME=n timeout 3 " + std::string(gateway_path) +
                     " 2>&1 | grep -q '^GATEWAY_E3_LINK must be zmq or posix$'")
                        .c_str()) == 0);
}

// ZMQ: a dApp that restarts within the heartbeat timeout stays on the RIC.
static void restarted_dapp_stays_advertised()
{
  fixture f;
  auto    d = f.advertise();
  d.reset();
  d = std::make_unique<dapp>("tok");
  CHECK(d->is_setup());
  d->subscribe();
  CHECK(f.quiet(1s));
  CHECK(f.hook.inventory.status_becomes(5, 1, true, true));
}

// ZMQ: a restarted dApp that does not subscribe again must not stay listed under the subscriptions of its old session.
static void restarted_dapp_without_subscription_is_withdrawn()
{
  setenv("GATEWAY_HEARTBEAT_TIMEOUT_MS", "1500", 1);
  fixture f;
  unsetenv("GATEWAY_HEARTBEAT_TIMEOUT_MS");
  auto d = f.advertise();
  d.reset();
  d = std::make_unique<dapp>("tok");
  CHECK(d->is_setup());
  CHECK(f.quiet(500ms)); // the old session was replaced, not timed out
  f.hook.expect(modify_frame({}));
  f.hook.send(confirmed_at(3));
  CHECK(f.hook.inventory.status_becomes(5, 1, true, false));
  CHECK(d->is_setup());
}

static void unknown_function_is_not_advertised()
{
  fixture f;
  dapp    d("tok");
  d.agent->subscribe(77, {1}, {});
  CHECK(f.quiet(500ms));
  CHECK(f.hook.inventory.status_becomes(5, 1, true, false));
}

// The heartbeats do not depend on Kubernetes, so neither does the withdrawal.
static void hung_api_server_does_not_delay_withdrawal()
{
  setenv("GATEWAY_HEARTBEAT_TIMEOUT_MS", "500", 1);
  fixture f;
  unsetenv("GATEWAY_HEARTBEAT_TIMEOUT_MS");
  auto d                       = f.advertise();
  f.hook.inventory.hang_writes = true;
  f.hook.send(lost); // causes a status write
  std::this_thread::sleep_for(100ms);
  const auto start = sys_clock::now();
  d.reset();
  f.hook.expect(modify_frame({}));
  CHECK(sys_clock::now() - start < 1500ms);
  // The status catches up once the API server answers.
  f.hook.inventory.hang_writes = false;
  f.hook.send(confirmed_at(3));
  CHECK(f.hook.inventory.status_becomes(5, 1, false, false));
}

// Changes that wait behind a hung status write must not go out before the Register of a new hook connection.
static void hook_reconnect_during_hung_write()
{
  fixture f;
  CHECK(f.hook.inventory.status_becomes(5, 1, false, false));
  f.hook.inventory.hang_writes = true;
  dapp d("tok");
  CHECK(d.is_setup());
  d.subscribe();
  std::this_thread::sleep_for(500ms);
  shutdown(f.hook.conn, SHUT_RDWR);
  f.hook.expect_registration({{5, {1}}});
}

static void token_rotation_releases_dapp()
{
  fixture f;
  auto    d = f.advertise();
  f.hook.inventory.set_spec(spec(5, tok2_hash, 2));
  f.hook.expect(modify_frame({}));
  CHECK(f.hook.inventory.status_becomes(5, 2, false, false));
  CHECK(eventually([&] { return !d->is_setup(); }));
  f.hook.send(confirmed_at(3));
  dapp renewed("tok2");
  CHECK(renewed.is_setup());
  CHECK(f.hook.inventory.status_becomes(5, 2, true, false));
}

static void hook_reconnect_registers_live_dapps()
{
  fixture f;
  auto    d = f.advertise();
  shutdown(f.hook.conn, SHUT_RDWR);
  f.hook.expect_registration({{5, {1}}});
}

static void e2_node_id_is_written()
{
  fixture f;
  CHECK(eventually([&] { return f.hook.inventory.status().value("e2NodeId", "") == "du"; }));
}

// The Hello arrives while a write without the ID runs, and the watch event of that write comes before its answer.
static void e2_node_id_is_written_after_a_running_write()
{
  fake_hook hook(false);
  hook.inventory.late_replies = true;
  hook.inventory.set_spec(spec(5, tok_hash));
  hook.pid = start_gateway();
  hook.accept_gateway();
  CHECK(hook.inventory.status_becomes(5, 1, false, false));
  hook.send(hello);
  CHECK(eventually([&] { return hook.inventory.status().value("e2NodeId", "") == "du"; }));
}

// Rule 5: what the previous Gateway wrote must be reset before this one is ready.
static void not_ready_before_reset()
{
  fake_hook hook(false);
  hook.inventory.set_spec(spec(5, tok_hash));
  hook.inventory.set_status({{{"dappId", 5}, {"generation", 1}, {"registered", true}, {"advertised", true}}});
  hook.inventory.refuse_writes = true;
  hook.pid                     = start_gateway();
  hook.expect_registration();
  hook.send(confirmed_at(1));
  std::this_thread::sleep_for(1s);
  CHECK(!ready());
  // The Gateway retries the write although the inventory does not change.
  hook.inventory.refuse_writes = false;
  CHECK(hook.inventory.status_becomes(5, 1, false, false));
  CHECK(state_becomes("confirmed") && ready());
}

static void state_changes_are_logged()
{
  gateway_log = "/tmp/gateway_e3_test.log";
  {
    fixture f;
    dapp    bad("wrong-token", 0ms);
    auto    d = f.advertise();
    CHECK(eventually([] {
      std::ifstream     file(gateway_log);
      const std::string log((std::istreambuf_iterator<char>(file)), {});
      return log.find("event=status_written dapp=5 generation=1 registered=true advertised=true") != std::string::npos;
    }));
  }
  std::ifstream     file(gateway_log);
  const std::string log((std::istreambuf_iterator<char>(file)), {});
  gateway_log = nullptr;
  for (const char* line : {" event=setup_rejected ", " event=setup_accepted dapp=5", " event=subscribed dapp=5",
                           " event=advertise_sent dapp=5", " event=advertised dapp=5"}) {
    CHECK(log.find(line) != std::string::npos);
  }
  for (const char* secret : {"tok\n", "tok ", "wrong-token", "secret-name", tok_hash}) {
    CHECK(log.find(secret) == std::string::npos);
  }
}

// Runs all tests, or the one named in the second argument.
int main(int argc, char** argv)
{
  CHECK(argc >= 2);
  gateway_path = argv[1];
#define RUN(test)                                                                                                      \
  if (argc < 3 || std::strcmp(argv[2], #test) == 0) {                                                                  \
    std::fprintf(stderr, "== %s\n", #test);                                                                            \
    test();                                                                                                            \
  }
  RUN(valid_token_is_advertised);
  RUN(wrong_token_rejected);
  RUN(du_metrics_reach_dapp);
  RUN(dapp_killed_is_withdrawn);
  RUN(silent_dapp_is_withdrawn);
  RUN(unknown_link_is_refused);
  if (posix) {
    RUN(closed_connection_is_withdrawn_at_once);
    RUN(restarted_dapp_is_advertised_again);
  } else {
    RUN(restarted_dapp_stays_advertised);
    RUN(restarted_dapp_without_subscription_is_withdrawn);
  }
  RUN(unknown_function_is_not_advertised);
  RUN(hung_api_server_does_not_delay_withdrawal);
  RUN(hook_reconnect_during_hung_write);
  RUN(token_rotation_releases_dapp);
  RUN(hook_reconnect_registers_live_dapps);
  RUN(e2_node_id_is_written);
  RUN(e2_node_id_is_written_after_a_running_write);
  RUN(not_ready_before_reset);
  RUN(state_changes_are_logged);
  std::fprintf(stderr, "e3 tests passed\n");
}
