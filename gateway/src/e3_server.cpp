#include "e3_server.h"

#include <atomic>
#include <cstdio>
#include <libe3/logger.hpp>

namespace {

// libe3 needs a service model to announce the function and accept subscriptions. The data comes from outside.
class du_metrics_model : public libe3::ServiceModel
{
public:
  std::string           name() const override { return "DU-METRICS"; }
  uint32_t              version() const override { return 1; }
  uint32_t              ran_function_id() const override { return du_metrics_function; }
  std::vector<uint32_t> telemetry_ids() const override { return {du_metrics_telemetry}; }
  std::vector<uint32_t> control_ids() const override { return {}; }
  // E3AP requires at least one byte. Without it libe3 leaves the function out of the setup response.
  std::vector<uint8_t> ran_function_data() const override
  {
    const std::string n = name();
    return {n.begin(), n.end()};
  }
  libe3::ErrorCode init() override { return libe3::ErrorCode::SUCCESS; }
  void             destroy() override {}
  libe3::ErrorCode start() override
  {
    running = true;
    return libe3::ErrorCode::SUCCESS;
  }
  void             stop() override { running = false; }
  bool             is_running() const override { return running; }
  libe3::ErrorCode handle_control_action(uint32_t, const libe3::DAppControlAction&) override
  {
    return libe3::ErrorCode::INVALID_PARAM;
  }

private:
  std::atomic<bool> running{false};
};

} // namespace

// Set on the thread that runs the setups, by the validator.
static thread_local bool on_setup_thread = false;

static libe3::E3Config make_config(libe3::E3LinkLayer                                                link,
                                   const std::string&                                                ipc_dir,
                                   std::chrono::milliseconds                                         heartbeat_timeout,
                                   std::function<std::optional<uint32_t>(const std::string& token)> validator)
{
  libe3::E3Config c;
  c.role                = libe3::E3Role::RAN;
  c.ran_identifier      = "orca-gateway";
  c.link_layer          = link;
  // POSIX has one socket for everything and ignores the other two endpoints.
  c.setup_endpoint      = "ipc://" + ipc_dir + (link == libe3::E3LinkLayer::POSIX ? "/e3" : "/setup");
  c.subscriber_endpoint = "ipc://" + ipc_dir + "/dapp_socket";
  c.publisher_endpoint  = "ipc://" + ipc_dir + "/e3_socket";
  c.heartbeat_timeout   = heartbeat_timeout;
  c.log_level           = 2; // libe3 logs dApp names at info
  c.setup_validator     = [validator = std::move(validator)](const libe3::SetupRequest& r) {
    on_setup_thread = true;
    return validator(r.auth_token);
  };
  return c;
}

e3_server::e3_server(libe3::E3LinkLayer                                                link,
                     std::string                                                       ipc_dir,
                     std::chrono::milliseconds                                         heartbeat_timeout,
                     std::function<std::optional<uint32_t>(const std::string& token)> validator,
                     libe3::DAppEventHandler                                           on_event) :
  agent(make_config(link, ipc_dir, heartbeat_timeout, std::move(validator)))
{
  // By default libe3 logs to a file in /tmp, which kubectl logs does not show.
  libe3::Logger::instance().set_callback([](libe3::LogLevel, const std::string& component, const std::string& message) {
    // These lines quote the name the dApp gave itself. The Gateway logs rejected setups without it.
    if (message.find("dApp '") != std::string::npos) {
      return;
    }
    std::fprintf(stderr, "libe3 %s: %s\n", component.c_str(), message.c_str());
  });
  agent.set_dapp_event_handler(
      [on_event = std::move(on_event)](libe3::DAppEvent event, uint32_t dapp_id, uint32_t function) {
        // On the setup thread, libe3 unsubscribes only the session that the new one replaces. Passing it on would
        // withdraw the dApp from the RIC for a moment.
        if (event == libe3::DAppEvent::UNSUBSCRIBED && on_setup_thread) {
          return;
        }
        on_event(event, dapp_id, function);
      });
}

bool e3_server::start()
{
  libe3::ErrorCode result = agent.register_sm(std::make_unique<du_metrics_model>());
  if (result == libe3::ErrorCode::SUCCESS) {
    result = agent.start();
  }
  if (result != libe3::ErrorCode::SUCCESS) {
    std::fprintf(stderr, "Failed to start the E3 server: %s\n", libe3::error_code_to_string(result));
  }
  return result == libe3::ErrorCode::SUCCESS;
}

void e3_server::publish_du_metrics(const std::vector<uint8_t>& payload)
{
  for (uint32_t id : agent.get_ran_function_subscribers(du_metrics_function)) {
    agent.send_indication(id, du_metrics_function, payload);
  }
}

void e3_server::release(uint32_t dapp_id)
{
  agent.release_dapp(dapp_id);
}
