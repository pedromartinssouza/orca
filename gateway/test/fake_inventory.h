// Fake API server that stores the DappInventory "node-a": get, list, watch and conditional status patches.
#pragma once

#include "fake_api_server.h"

#include <chrono>
#include <nlohmann/json.hpp>

class fake_inventory
{
public:
  using json = nlohmann::json;

  ~fake_inventory() { stopped = true; }

  std::string url() const { return server.url(); }

  // While set, status patches get a 500.
  std::atomic<bool> refuse_writes{false};
  // While set, the answer to a status patch comes long after its watch event.
  std::atomic<bool> late_replies{false};
  // While set, status patches get no answer.
  std::atomic<bool> hang_writes{false};

  void set_spec(json entries) { change("spec", std::move(entries)); }
  void set_status(json entries) { change("status", std::move(entries)); }

  json status()
  {
    std::lock_guard<std::mutex> lock(mutex);
    return object["status"];
  }

  // Waits for the status entry of the dApp.
  bool status_becomes(uint32_t id, int64_t generation, bool registered, bool advertised)
  {
    const json want = {
        {"dappId", id}, {"generation", generation}, {"registered", registered}, {"advertised", advertised}};
    for (int i = 0; i != 250; ++i) {
      const json now = status();
      for (const json& e : now["entries"]) {
        if (e == want) {
          return true;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
  }

private:
  void change(const char* part, json entries)
  {
    std::lock_guard<std::mutex> lock(mutex);
    object[part]["entries"] = std::move(entries);
    bump();
  }

  void bump() { object["metadata"]["resourceVersion"] = std::to_string(++version); }

  void serve(int fd, const http_request& r)
  {
    std::unique_lock<std::mutex> lock(mutex);
    if (r.method == "PATCH") {
      const json patch = json::parse(r.body);
      while (hang_writes && !stopped) {
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        lock.lock();
      }
      if (refuse_writes) {
        return fake_api_server::reply(fd, 500, "{}");
      }
      if (patch["metadata"]["resourceVersion"] != object["metadata"]["resourceVersion"]) {
        return fake_api_server::reply(fd, 409, "{}");
      }
      json next = object;
      next.merge_patch(patch);
      // Like the API server, a patch that changes nothing makes no new version.
      if (next != object) {
        object = std::move(next);
        bump();
      }
      if (late_replies) {
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        lock.lock();
      }
      return fake_api_server::reply(fd, 200, object.dump());
    }
    if (r.target.find("fieldSelector") == std::string::npos) {
      return fake_api_server::reply(fd, 200, object.dump());
    }
    if (r.target.find("watch=") == std::string::npos) {
      return fake_api_server::reply(
          fd, 200, json{{"metadata", object["metadata"]}, {"items", json::array({object})}}.dump());
    }
    fake_api_server::start_stream(fd);
    int sent = std::stoi(r.target.substr(r.target.find("resourceVersion=") + 16));
    while (!stopped) {
      if (sent != version) {
        sent = version;
        fake_api_server::write(fd, json{{"type", "MODIFIED"}, {"object", object}}.dump() + "\n");
      }
      lock.unlock();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      lock.lock();
    }
  }

  std::mutex        mutex;
  std::atomic<bool> stopped{false};
  int               version = 1;
  json              object  = {{"metadata", {{"name", "node-a"}, {"resourceVersion", "1"}}},
                               {"spec", {{"entries", json::array()}}},
                               {"status", {{"entries", json::array()}}}};
  fake_api_server   server{[this](int fd, const http_request& r) { serve(fd, r); }}; // last: it uses the others
};
