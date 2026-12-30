// E3 side of the Gateway: the libe3 agent in the RAN role, with the DU metrics as its only E3 service.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <libe3/libe3.hpp>
#include <optional>
#include <string>
#include <vector>

// E3 RAN function of the DU metrics and its only telemetry ID.
inline constexpr uint32_t du_metrics_function  = 1;
inline constexpr uint32_t du_metrics_telemetry = 1;

class e3_server
{
public:
  // The validator returns the dApp ID for a token, or nullopt to reject the setup. After it accepts, on_event reports
  // REGISTERED for that ID on the same thread, before the next validator call. Both run on libe3 threads: they must not
  // block for long, and on_event must not call release. A setup that replaces a session reports only REGISTERED.
  e3_server(libe3::E3LinkLayer                                                link,
            std::string                                                       ipc_dir,
            std::chrono::milliseconds                                         heartbeat_timeout,
            std::function<std::optional<uint32_t>(const std::string& token)> validator,
            libe3::DAppEventHandler                                           on_event);

  bool start();

  // Thread-safe. Sends the payload unchanged to every subscribed dApp.
  void publish_du_metrics(const std::vector<uint8_t>& payload);
  // Ends the session of the dApp, which must set up again.
  void release(uint32_t dapp_id);

private:
  libe3::E3Agent agent;
};
