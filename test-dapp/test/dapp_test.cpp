// Tests of the metrics decoder and of the test-dapp binary against a libe3 RAN agent in this process.

#include "du_metrics.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <libe3/libe3.hpp>
#include <mutex>
#include <string>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace std::chrono_literals;
using sys_clock = std::chrono::steady_clock;

#define CHECK(cond)                                                                                                    \
  do {                                                                                                                 \
    if (!(cond)) {                                                                                                     \
      std::fprintf(stderr, "%s:%d: %s: CHECK(%s) failed\n", __FILE__, __LINE__, __func__, #cond);                      \
      std::_Exit(1);                                                                                                   \
    }                                                                                                                  \
  } while (0)

static const char* dapp_path;

// The link under test. The test-dapp inherits the variable.
static const bool posix = std::getenv("E3_LINK") && std::strcmp(std::getenv("E3_LINK"), "posix") == 0;

// The bytes of du_metrics_layout_v2 in OCUDU's e2_ext_du_metrics_test.
static const std::vector<uint8_t> layout_v2 = {
    2,    0x00, 0x06, 0x46, 0xc9, 0x7b, 0x8f, 0x12, 0x34,             // version, time
    0x00, 0x01, 0x00, 0x34, 0x00, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x05, 0x00, 0x01, // cell
    0x46, 0x01, 0x00, 0x00, 0x04, 0xd2, 0x00, 0x00, 0x00, 0x38, 27,   20};              // UE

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

static void decodes_layout_v2()
{
  const auto m = decode_du_metrics(layout_v2);
  CHECK(m && m->pci == 1 && m->ues == 1 && m->dl_kbps == 1234);
  CHECK(m->time_us == 0x000646c97b8f1234);
}

static void rejects_malformed_metrics()
{
  auto bad = layout_v2;
  bad.pop_back();
  CHECK(!decode_du_metrics(bad));
  bad = layout_v2;
  bad.push_back(0);
  CHECK(!decode_du_metrics(bad));
  bad    = layout_v2;
  bad[0] = 1;
  CHECK(!decode_du_metrics(bad));
  CHECK(!decode_du_metrics({}));
  CHECK(!decode_du_metrics({1, 0}));
}

class metrics_model : public libe3::ServiceModel
{
public:
  std::string           name() const override { return "DU-METRICS"; }
  uint32_t              version() const override { return 1; }
  uint32_t              ran_function_id() const override { return 1; }
  std::vector<uint32_t> telemetry_ids() const override { return {1}; }
  std::vector<uint32_t> control_ids() const override { return {}; }
  std::vector<uint8_t>  ran_function_data() const override { return {1}; }
  libe3::ErrorCode      init() override { return libe3::ErrorCode::SUCCESS; }
  void                  destroy() override {}
  libe3::ErrorCode      start() override { return libe3::ErrorCode::SUCCESS; }
  void                  stop() override {}
  bool                  is_running() const override { return true; }
  libe3::ErrorCode      handle_control_action(uint32_t, const libe3::DAppControlAction&) override
  {
    return libe3::ErrorCode::INVALID_PARAM;
  }
};

// A running test-dapp and the RAN agent it talks to, which accepts "tok" as dApp 5.
struct fixture {
  explicit fixture(const std::string& token = "tok\n")
  {
    CHECK(mkdtemp(dir) != nullptr);
    std::ofstream(file("token")) << token;
    start_ran();

    setenv("E3_IPC_DIR", dir, 1);
    setenv("E3_TOKEN_FILE", file("token").c_str(), 1);
    pid = fork();
    if (pid == 0) {
      prctl(PR_SET_PDEATHSIG, SIGKILL);
      dup2(open(file("log").c_str(), O_WRONLY | O_CREAT, 0600), STDERR_FILENO);
      execl(dapp_path, dapp_path, nullptr);
      _exit(127);
    }
  }
  void start_ran()
  {
    libe3::E3Config c;
    c.role                = libe3::E3Role::RAN;
    c.ran_identifier      = "test";
    c.link_layer          = posix ? libe3::E3LinkLayer::POSIX : libe3::E3LinkLayer::ZMQ;
    c.setup_endpoint      = "ipc://" + file(posix ? "e3" : "setup");
    c.heartbeat_timeout   = 3s;
    c.subscriber_endpoint = "ipc://" + file("dapp_socket");
    c.publisher_endpoint  = "ipc://" + file("e3_socket");
    c.log_level           = 0;
    c.setup_validator     = [this](const libe3::SetupRequest& r) {
      ++setups;
      return r.auth_token == "tok" ? std::optional<uint32_t>(5) : std::nullopt;
    };
    ran = std::make_unique<libe3::E3Agent>(c);
    CHECK(ran->register_sm(std::make_unique<metrics_model>()) == libe3::ErrorCode::SUCCESS);
    CHECK(ran->start() == libe3::ErrorCode::SUCCESS);
  }
  ~fixture()
  {
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
  }
  std::string file(const char* name) const { return std::string(dir) + "/" + name; }
  std::string log() const
  {
    std::ifstream f(file("log"));
    return {std::istreambuf_iterator<char>(f), {}};
  }
  bool subscribed() const { return ran->get_dapp_subscriptions(5) == std::vector<uint32_t>{1}; }

  char                            dir[32] = "/tmp/dapp_test_XXXXXX";
  std::atomic<int>                setups{0};
  pid_t                           pid = -1;
  std::unique_ptr<libe3::E3Agent> ran;
};

static void logs_indications()
{
  fixture f;
  CHECK(eventually([&] { return f.subscribed(); }));
  // The first messages may precede the ZeroMQ subscription.
  CHECK(eventually([&] {
    // Stamped 20 ms ago.
    auto     payload = layout_v2;
    uint64_t time    = std::chrono::duration_cast<std::chrono::microseconds>(
                        (std::chrono::system_clock::now() - 20ms).time_since_epoch())
                        .count();
    for (int i = 8; i != 0; --i, time >>= 8) {
      payload[i] = uint8_t(time);
    }
    f.ran->send_indication(5, 1, payload);
    std::this_thread::sleep_for(50ms);
    return f.log().find(" indication seq=2 pci=1 ues=1 dl_kbps=1234 age_us=2") != std::string::npos;
  }));
}

static void dapp_sets_up_again_after_release()
{
  fixture f;
  CHECK(eventually([&] { return f.subscribed(); }));
  CHECK(f.ran->release_dapp(5) == libe3::ErrorCode::SUCCESS);
  CHECK(!f.subscribed());
  CHECK(eventually([&] { return f.subscribed(); }, 2s));
  CHECK(f.setups == 2);
}

static void dapp_sets_up_again_after_a_gateway_restart()
{
  fixture f;
  CHECK(eventually([&] { return f.subscribed(); }));
  f.ran.reset();
  f.start_ran();
  CHECK(eventually([&] { return f.subscribed(); }));
}

static void unknown_link_is_refused()
{
  // grep succeeds only if the dApp says why it stopped.
  CHECK(std::system(("E3_LINK=tcp timeout 3 " + std::string(dapp_path) +
                     " 2>&1 | grep -q 'E3_LINK must be zmq or posix$'")
                        .c_str()) == 0);
}

// The kubelet may update the token after the dApp started.
static void rejected_dapp_backs_off_and_reads_the_token_again()
{
  fixture f("old");
  CHECK(eventually([&] { return f.setups >= 2; }));
  std::this_thread::sleep_for(1s);
  CHECK(f.setups <= 5);
  std::ofstream(f.file("token")) << "tok";
  CHECK(eventually([&] { return f.subscribed(); }));
  CHECK(f.log().find("tok") == std::string::npos);
}

static void sigterm_ends_the_dapp()
{
  fixture f;
  CHECK(eventually([&] { return f.subscribed(); }));
  kill(f.pid, SIGTERM);
  int status = -1;
  CHECK(eventually([&] { return waitpid(f.pid, &status, WNOHANG) == f.pid; }, 1s));
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

// Runs all tests, or the one named in the second argument.
int main(int argc, char** argv)
{
  CHECK(argc >= 2);
  dapp_path = argv[1];
#define RUN(test)                                                                                                      \
  if (argc < 3 || std::string(argv[2]) == #test) {                                                                     \
    std::fprintf(stderr, "== %s\n", #test);                                                                            \
    test();                                                                                                            \
  }
  RUN(decodes_layout_v2);
  RUN(rejects_malformed_metrics);
  RUN(logs_indications);
  RUN(dapp_sets_up_again_after_release);
  RUN(dapp_sets_up_again_after_a_gateway_restart);
  RUN(unknown_link_is_refused);
  RUN(rejected_dapp_backs_off_and_reads_the_token_again);
  RUN(sigterm_ends_the_dapp);
  std::fprintf(stderr, "test dApp tests passed\n");
}
