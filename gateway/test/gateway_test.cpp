// Tests of the encoder and of the gateway binary against a fake DU hook. The frames of the fake hook are written as raw
// bytes from the protocol table, so they do not depend on the Gateway's own protocol code.

#include "e2sm_dapp_definition.h"
#include "hook_client.h"
#include "E2SM-DAPP-RANFunctionDefinition.h"
#include "DAppE3Subscription-Item.h"
#include "DAppE3Subscription-List.h"
#include "RANFunctionDefinition-Report-Item.h"
#include "RANFunctionDefinition-Report.h"
#include "SubscribedE3RANFunction-ID.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using bytes     = std::vector<uint8_t>;
using sys_clock = std::chrono::steady_clock;

#define CHECK(cond)                                                                                                    \
  do {                                                                                                                 \
    if (!(cond)) {                                                                                                     \
      std::fprintf(stderr, "%s:%d: %s: CHECK(%s) failed\n", __FILE__, __LINE__, __func__, #cond);                      \
      std::exit(1);                                                                                                    \
    }                                                                                                                  \
  } while (0)

static const char* gateway_path;

static const bytes hello         = {0, 0, 0, 7, 1, 1, 0, 2, 'd', 'u', 1};
static const bytes confirmed     = {0, 0, 0, 8, 1, 5, 0, 255, 0, 0, 1, 0};
static const bytes pending       = {0, 0, 0, 8, 1, 5, 0, 255, 2, 0, 0, 0};
static const bytes ric_rejected  = {0, 0, 0, 8, 1, 5, 0, 255, 1, 0, 0, 1};
static const bytes owned_by_peer = {0, 0, 0, 8, 1, 5, 0, 0, 1, 0, 0, 3};
static const bytes resynced      = {0, 0, 0, 6, 1, 6, 0, 255, 0, 2};
static const bytes lost          = {0, 0, 0, 2, 1, 7};

static int start_gateway(const char* arg = nullptr)
{
  int pid = fork();
  if (pid == 0) {
    // A failed check must not leave a Gateway running.
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    execl(gateway_path, gateway_path, arg, nullptr);
    _exit(127);
  }
  return pid;
}

static int exit_code(int pid)
{
  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static bool ready()
{
  return exit_code(start_gateway("--check-ready")) == 0;
}

// Waits for the state file to hold the expected state.
static bool state_becomes(const std::string& expected)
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

  // Accepts the Gateway, says Hello and expects its Register.
  void expect_registration();

  int listener = -1;
  int conn     = -1;
  int pid      = -1;
};

static bytes register_frame()
{
  const std::string oid = "1.3.6.1.4.1.53148.1.1.255.3";
  const bytes       def = encode_e2sm_dapp_ran_function_definition({});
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

void fake_hook::expect_registration()
{
  accept_gateway();
  send(hello);
  expect(register_frame());
}

static void definition_decodes()
{
  const bytes def = encode_e2sm_dapp_ran_function_definition({});
  CHECK(!def.empty());
  CHECK(def == encode_e2sm_dapp_ran_function_definition({}));

  E2SM_DAPP_RANFunctionDefinition_t* msg = nullptr;
  asn_dec_rval_t                     res = aper_decode_complete(
      nullptr, &asn_DEF_E2SM_DAPP_RANFunctionDefinition, reinterpret_cast<void**>(&msg), def.data(), def.size());
  CHECK(res.code == RC_OK);
  auto text = [](const PrintableString_t& s) { return std::string(reinterpret_cast<const char*>(s.buf), s.size); };
  CHECK(text(msg->ranFunction_Name.ranFunction_ShortName) == "E2SM-DAPP");
  CHECK(text(msg->ranFunction_Name.ranFunction_E2SM_OID) == "1.3.6.1.4.1.53148.1.1.255.3");
  CHECK(text(msg->ranFunction_Name.ranFunction_Description) == "DAPP Service Model for E2/E3 bridge");
  CHECK(msg->ranFunction_Name.ranFunction_Instance == nullptr);
  CHECK(msg->ranFunctionDefinition_EventTrigger == nullptr && msg->ranFunctionDefinition_Report == nullptr &&
        msg->ranFunctionDefinition_Control == nullptr);
  ASN_STRUCT_FREE(asn_DEF_E2SM_DAPP_RANFunctionDefinition, msg);
}

// Decodes the dApp list of the only Report item, as (dApp ID, E3 RAN Functions) pairs.
static std::vector<dapp_subscription> decoded_dapps(const bytes& def)
{
  E2SM_DAPP_RANFunctionDefinition_t* msg = nullptr;
  asn_dec_rval_t                     res = aper_decode_complete(
      nullptr, &asn_DEF_E2SM_DAPP_RANFunctionDefinition, reinterpret_cast<void**>(&msg), def.data(), def.size());
  CHECK(res.code == RC_OK && msg->ranFunctionDefinition_Report != nullptr);
  const auto& styles = msg->ranFunctionDefinition_Report->ric_ReportStyle_List.list;
  CHECK(styles.count == 1);
  const RANFunctionDefinition_Report_Item_t* item = styles.array[0];
  CHECK(item->ric_ReportStyle_Type == 1 && item->ric_IndicationHeaderFormat_Type == 1 &&
        item->ric_IndicationMessageFormat_Type == 1);
  CHECK(std::string(reinterpret_cast<const char*>(item->ric_ReportStyle_Name.buf), item->ric_ReportStyle_Name.size) ==
        "dApp E3 subscriptions");
  CHECK(item->dappE3Subscriptions != nullptr);
  std::vector<dapp_subscription> out;
  for (int i = 0; i != item->dappE3Subscriptions->list.count; ++i) {
    const auto*       d = item->dappE3Subscriptions->list.array[i];
    dapp_subscription sub;
    sub.dapp_id = d->dapp_id;
    for (int j = 0; j != d->subscribed_e3_ran_functions.list.count; ++j) {
      sub.e3_ran_functions.push_back(*d->subscribed_e3_ran_functions.list.array[j]);
    }
    out.push_back(sub);
  }
  ASN_STRUCT_FREE(asn_DEF_E2SM_DAPP_RANFunctionDefinition, msg);
  return out;
}

static void definition_lists_dapps()
{
  const bytes def = encode_e2sm_dapp_ran_function_definition({{7, {1}}, {3, {1, 2}}});
  CHECK(!def.empty());
  const auto dapps = decoded_dapps(def);
  CHECK(dapps.size() == 2);
  CHECK(dapps[0].dapp_id == 3 && dapps[0].e3_ran_functions == std::vector<uint32_t>({1, 2}));
  CHECK(dapps[1].dapp_id == 7 && dapps[1].e3_ran_functions == std::vector<uint32_t>({1}));
  // Empty input is the Milestone 1 definition: no Report at all.
  const bytes milestone1 = {0,  16, 69, 50, 83, 77, 45, 68, 65, 80, 80, 0,  0,  26, 49, 46, 51, 46,  54,  46,  49,
                            46, 52, 46, 49, 46, 53, 51, 49, 52, 56, 46, 49, 46, 49, 46, 50, 53, 53,  46,  51,  17,
                            0,  68, 65, 80, 80, 32, 83, 101, 114, 118, 105, 99, 101, 32, 77, 111, 100, 101, 108, 32,
                            102, 111, 114, 32, 69, 50, 47, 69, 51, 32, 98, 114, 105, 100, 103, 101};
  CHECK(encode_e2sm_dapp_ran_function_definition({}) == milestone1);
}

static void definition_skips_dapp_without_functions()
{
  const bytes valid = encode_e2sm_dapp_ran_function_definition({{3, {1}}});
  CHECK(!valid.empty());
  CHECK(encode_e2sm_dapp_ran_function_definition({{3, {1}}, {5, {}}}) == valid);
  CHECK(encode_e2sm_dapp_ran_function_definition({{5, {}}}) == encode_e2sm_dapp_ran_function_definition({}));
}

static void definition_merges_duplicate_ids()
{
  const auto dapps = decoded_dapps(encode_e2sm_dapp_ran_function_definition({{3, {2, 1}}, {3, {2, 4}}, {1, {9}}}));
  CHECK(dapps.size() == 2);
  CHECK(dapps[0].dapp_id == 1 && dapps[0].e3_ran_functions == std::vector<uint32_t>({9}));
  CHECK(dapps[1].dapp_id == 3 && dapps[1].e3_ran_functions == std::vector<uint32_t>({1, 2, 4}));
}

// A hook_client in this process, which talks to a fake hook.
struct client_fixture {
  client_fixture() : hook(false)
  {
    events.on_hello      = [this](std::string n, bool up) { log("hello " + n + (up ? " up" : " down")); };
    events.on_result     = [this](uint16_t id, uint8_t o, uint16_t r, uint8_t why) {
      log("result " + std::to_string(id) + " " + std::to_string(o) + " " + std::to_string(r) + " " + std::to_string(why));
    };
    events.on_resynced   = [this](uint16_t id, uint16_t r) { log("resynced " + std::to_string(id) + " " + std::to_string(r)); };
    events.on_lost       = [this] { log("lost"); };
    events.on_data       = [this](uint8_t st, uint32_t seq, bytes p) {
      std::string s = "data " + std::to_string(st) + " " + std::to_string(seq) + " ";
      for (uint8_t b : p) {
        s += char(b);
      }
      log(s);
    };
    events.on_disconnected = [this] { log("disconnected"); };
    client = std::make_unique<hook_client>("/tmp/gateway_test.sock", events);
    thread = std::thread([this] { client->run(); });
    hook.accept_gateway();
  }
  ~client_fixture()
  {
    client->stop();
    thread.join();
  }
  void log(const std::string& s)
  {
    std::lock_guard<std::mutex> lock(mutex);
    events_seen.push_back(s);
  }
  std::vector<std::string> seen()
  {
    for (int i = 0; i != 100; ++i) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (events_seen.size() >= expected) {
          return events_seen;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return events_seen;
  }
  fake_hook                     hook;
  hook_events                   events;
  std::unique_ptr<hook_client>  client;
  std::thread                   thread;
  std::mutex                    mutex;
  std::vector<std::string>      events_seen;
  size_t                        expected = 0;
};

static void hook_client_forwards_events()
{
  client_fixture f;
  f.hook.send(hello);
  f.hook.send(confirmed);
  f.hook.send(resynced);
  f.hook.send(lost);
  f.hook.send({0, 0, 0, 14, 1, 9, 1, 0, 0, 1, 2, 0, 0, 0, 3, 'a', 'b', 'c'});
  f.expected = 5;
  const std::vector<std::string> want = {
      "hello du up", "result 255 0 1 0", "resynced 255 2", "lost", "data 1 258 abc"};
  CHECK(f.seen() == want);
  shutdown(f.hook.conn, SHUT_RDWR);
  f.expected = 6;
  CHECK(f.seen().back() == "disconnected");
}

static void hook_client_sends_modify_and_subscribe()
{
  client_fixture f;
  f.hook.send(hello);
  CHECK(f.client->send_modify(255, {9, 8}));
  f.hook.expect({0, 0, 0, 10, 1, 3, 0, 255, 0, 0, 0, 2, 9, 8});
  CHECK(f.client->send_subscribe(1));
  f.hook.expect({0, 0, 0, 3, 1, 8, 1});
  CHECK(f.client->send_register({5}));
  f.hook.expect(bytes{0, 0, 0, 36, 1, 2, 0, 27, '1', '.', '3', '.', '6', '.', '1', '.', '4', '.', '1', '.', '5', '3', '1',
                      '4', '8', '.', '1', '.', '1', '.', '2', '5', '5', '.', '3', 0, 0, 0, 1, 5});
}

static void client_registers_and_handles_result()
{
  fake_hook hook;
  hook.expect_registration();
  CHECK(!ready());
  hook.send(pending);
  CHECK(state_becomes("pending") && ready());
  hook.send(confirmed);
  CHECK(state_becomes("confirmed") && ready());
  hook.send(lost);
  CHECK(state_becomes("pending") && ready());
  hook.send(resynced);
  CHECK(state_becomes("confirmed"));
  hook.send(ric_rejected);
  CHECK(state_becomes("rejected") && !ready());
}

static void sigterm_exits_without_deregister()
{
  fake_hook hook;
  hook.expect_registration();
  hook.send(confirmed);
  CHECK(state_becomes("confirmed"));
  const auto start = sys_clock::now();
  kill(hook.pid, SIGTERM);
  CHECK(exit_code(hook.pid) == 0);
  CHECK(sys_clock::now() - start < std::chrono::seconds(1));
  CHECK(hook.closed_by_gateway());
  CHECK(!ready());
}

// During a pod replacement the old Gateway still owns the RAN Function. The new one must register within the 3 s grace
// time that starts when the old one disconnects.
static void registers_after_the_previous_owner_leaves()
{
  fake_hook hook;
  hook.expect_registration();
  hook.send(owned_by_peer);
  CHECK(state_becomes("rejected"));
  const auto start = sys_clock::now();
  hook.expect(register_frame());
  CHECK(sys_clock::now() - start < std::chrono::milliseconds(1500));
  hook.send(confirmed);
  CHECK(state_becomes("confirmed"));
}

// The DU does not retry after the RIC rejects the RAN Function. A new connection makes it send the update again.
static void reconnects_after_a_ric_rejection()
{
  fake_hook hook;
  hook.expect_registration();
  hook.send(ric_rejected);
  fake_hook::set_timeout(hook.conn, 15);
  CHECK(hook.closed_by_gateway());
  hook.expect_registration();

  // A rejection followed by good news keeps the connection.
  for (const bytes& good : {confirmed, resynced}) {
    hook.send(ric_rejected);
    hook.send(good);
    fake_hook::set_timeout(hook.conn, 11);
    CHECK(!hook.closed_by_gateway());
    CHECK(ready());
  }
}

static void failed_state_write_is_not_ready()
{
  fake_hook hook;
  hook.expect_registration();
  hook.send(confirmed);
  CHECK(state_becomes("confirmed"));
  CHECK(mkdir("/tmp/gateway.state.tmp", 0700) == 0);
  hook.send(ric_rejected);
  const bool removed = state_becomes("");
  rmdir("/tmp/gateway.state.tmp");
  CHECK(removed && !ready());
}

static void reconnects_after_socket_loss()
{
  fake_hook hook;
  hook.expect_registration();
  hook.send(confirmed);
  CHECK(state_becomes("confirmed"));
  shutdown(hook.conn, SHUT_RDWR);
  CHECK(state_becomes("disconnected") && !ready());
  hook.expect_registration();
}

static void invalid_frames_close_the_connection()
{
  const bytes invalid[] = {
      {0, 0, 0, 1, 1},                          // Shorter than version and type.
      {0, 1, 0, 1, 1, 5},                       // Longer than 64 KiB.
      {0, 0, 0, 2, 2, 7},                       // Unknown version.
      {0, 0, 0, 2, 1, 9},                       // Unknown type.
      {0, 0, 0, 7, 1, 5, 0, 255, 0, 0, 1},      // Truncated Result.
      {0, 0, 0, 3, 1, 7, 0},                    // Trailing byte.
      {0, 0, 0, 8, 1, 5, 0, 255, 3, 0, 1, 0},   // Unknown outcome.
  };
  for (const bytes& frame : invalid) {
    fake_hook hook;
    hook.expect_registration();
    hook.send(frame);
    CHECK(hook.closed_by_gateway());
  }

  // The string of this Hello is longer than its frame.
  fake_hook hook;
  hook.accept_gateway();
  hook.send({0, 0, 0, 5, 1, 1, 0, 200, 'd'});
  CHECK(hook.closed_by_gateway());
}

int main(int argc, char** argv)
{
  CHECK(argc == 2);
  gateway_path = argv[1];
#define RUN(test)                                                                                                      \
  std::fprintf(stderr, "== %s\n", #test);                                                                              \
  test()
  RUN(definition_decodes);
  RUN(definition_lists_dapps);
  RUN(definition_skips_dapp_without_functions);
  RUN(definition_merges_duplicate_ids);
  RUN(hook_client_forwards_events);
  RUN(hook_client_sends_modify_and_subscribe);
  RUN(client_registers_and_handles_result);
  RUN(sigterm_exits_without_deregister);
  RUN(registers_after_the_previous_owner_leaves);
  RUN(failed_state_write_is_not_ready);
  RUN(reconnects_after_a_ric_rejection);
  RUN(reconnects_after_socket_loss);
  RUN(invalid_frames_close_the_connection);
  std::fprintf(stderr, "all tests passed\n");
}
