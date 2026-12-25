// Tests of the DappInventory client against a fake API server.

#include "fake_api_server.h"
#include "kube.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <nlohmann/json.hpp>

#define CHECK(cond)                                                                                                    \
  do {                                                                                                                 \
    if (!(cond)) {                                                                                                     \
      std::fprintf(stderr, "%s:%d: %s: CHECK(%s) failed\n", __FILE__, __LINE__, __func__, #cond);                      \
      std::_Exit(1);                                                                                                   \
    }                                                                                                                  \
  } while (0)

using json   = nlohmann::json;
using server = fake_api_server;

static const std::string collection = "/apis/cache.orca.com/v1alpha1/dappinventories";

static json spec_json(uint32_t id, const std::string& hash, int64_t generation)
{
  return {{"dapp", {{"namespace", "ns"}, {"name", "d"}}},
          {"dappId", id},
          {"tokenHash", hash},
          {"generation", generation}};
}

static json inventory(const std::string& rv, json spec, json status = json::array())
{
  return {{"apiVersion", "cache.orca.com/v1alpha1"},
          {"kind", "DappInventory"},
          {"metadata", {{"name", "node-a"}, {"resourceVersion", rv}}},
          {"spec", {{"entries", std::move(spec)}}},
          {"status", {{"entries", std::move(status)}}}};
}

static std::string list_of(const std::string& rv, json items)
{
  return json{{"metadata", {{"resourceVersion", rv}}}, {"items", std::move(items)}}.dump();
}

static std::string event(const char* type, json object)
{
  return json{{"type", type}, {"object", std::move(object)}}.dump() + "\n";
}

static bool is_watch(const http_request& r)
{
  return r.target.find("watch=") != std::string::npos;
}

static kube_inventory client(const server& s, const std::string& token_file = "")
{
  return kube_inventory(s.url(), token_file, "", "node-a");
}

// Runs watch until it has reported count changes.
static std::vector<std::optional<inventory_snapshot>> watch_changes(const server& s, size_t count)
{
  std::vector<std::optional<inventory_snapshot>> seen;
  std::atomic<bool>                              stop{false};
  client(s).watch(
      [&](std::optional<inventory_snapshot> i) {
        seen.push_back(std::move(i));
        stop = seen.size() >= count;
      },
      stop);
  CHECK(seen.size() == count);
  return seen;
}

static void get_parses_inventory()
{
  server s([](int fd, const http_request& r) {
    CHECK(r.method == "GET" && r.target == collection + "/node-a");
    json i = inventory("42",
                       {spec_json(5, "aa", 1), spec_json(7, "bb", 3)},
                       {{{"dappId", 5}, {"generation", 1}, {"registered", true}, {"advertised", false}}});
    i["status"]["e2NodeId"] = "gnbd_1";
    server::reply(fd, 200, i.dump());
  });
  auto i = client(s).get();
  CHECK(i.has_value());
  CHECK(i->spec.size() == 2);
  CHECK(i->spec[0].dapp_id == 5 && i->spec[0].token_hash == "aa" && i->spec[0].generation == 1);
  CHECK(i->spec[1].dapp_id == 7 && i->spec[1].token_hash == "bb" && i->spec[1].generation == 3);
  CHECK((i->status == std::vector<status_entry>{{5, 1, true, false}}));
  CHECK(i->resource_version == "42");
  CHECK(i->e2_node_id == "gnbd_1");
}

// ORCA creates the inventory with neither entries nor status.
static void get_accepts_empty_inventory()
{
  server s([](int fd, const http_request&) {
    server::reply(fd, 200, R"({"metadata":{"name":"node-a","resourceVersion":"1"},"spec":{}})");
  });
  auto i = client(s).get();
  CHECK(i.has_value() && i->spec.empty() && i->status.empty() && i->e2_node_id.empty());
}

static void token_is_read_for_every_request()
{
  std::mutex  m;
  std::string headers;
  server      s([&](int fd, const http_request& r) {
    {
      std::lock_guard<std::mutex> lock(m);
      headers = r.headers;
    }
    server::reply(fd, 200, inventory("1", json::array()).dump());
  });
  const std::string file = "/tmp/kube_test.token";
  auto              c    = client(s, file);
  for (const std::string token : {"first", "second"}) {
    std::ofstream(file) << token << "\n";
    CHECK(c.get().has_value());
    std::lock_guard<std::mutex> lock(m);
    CHECK(headers.find("Authorization: Bearer " + token + "\r\n") != std::string::npos);
  }
  unlink(file.c_str());
}

static void patch_carries_resource_version()
{
  std::mutex   m;
  http_request got;
  server       s([&](int fd, const http_request& r) {
    std::lock_guard<std::mutex> lock(m);
    got = r;
    server::reply(fd, 200, inventory("43", json::array()).dump());
  });
  status_write w;
  w.entries                   = {{5, 2, true, false}};
  w.based_on_resource_version = "42";
  CHECK(client(s).patch_status(w, std::nullopt) == write_result::ok);

  std::lock_guard<std::mutex> lock(m);
  CHECK(got.method == "PATCH" && got.target == collection + "/node-a/status");
  CHECK(got.headers.find("Content-Type: application/merge-patch+json\r\n") != std::string::npos);
  const json entries = {{{"dappId", 5}, {"generation", 2}, {"registered", true}, {"advertised", false}}};
  CHECK((json::parse(got.body) == json{{"metadata", {{"resourceVersion", "42"}}}, {"status", {{"entries", entries}}}}));
}

// Removing the last entry needs an explicit empty list: a merge patch keeps what it does not name.
static void patch_carries_e2_node_id_and_empty_list()
{
  std::mutex  m;
  std::string body;
  server      s([&](int fd, const http_request& r) {
    std::lock_guard<std::mutex> lock(m);
    body = r.body;
    server::reply(fd, 200, "{}");
  });
  status_write w;
  w.based_on_resource_version = "42";
  CHECK(client(s).patch_status(w, "gnbd_1") == write_result::ok);
  std::lock_guard<std::mutex> lock(m);
  CHECK((json::parse(body)["status"] == json{{"entries", json::array()}, {"e2NodeId", "gnbd_1"}}));
}

static void patch_failure_is_an_error()
{
  std::atomic<int> requests{0};
  server           s([&](int fd, const http_request&) {
    ++requests;
    server::reply(fd, 403, "{}");
  });
  status_write w;
  // Without a resource version the API server would apply the patch unconditionally.
  CHECK(client(s).patch_status(w, std::nullopt) == write_result::error);
  CHECK(requests == 0);
  w.based_on_resource_version = "42";
  CHECK(client(s).patch_status(w, std::nullopt) == write_result::error);
  CHECK(requests == 1);
}

static void conflict_rereads_and_drops_stale_write()
{
  // The API server state: ORCA removed dApp 5 from the spec, which moved the inventory from version 10 to 11.
  std::mutex m;
  json       stored = inventory("11", json::array());
  server     s([&](int fd, const http_request& r) {
    std::lock_guard<std::mutex> lock(m);
    if (r.method == "PATCH") {
      const json patch = json::parse(r.body);
      if (patch["metadata"]["resourceVersion"] != stored["metadata"]["resourceVersion"]) {
        return server::reply(fd, 409, "{}");
      }
      stored.merge_patch(patch);
    }
    server::reply(fd, 200, stored.dump());
  });
  auto c = client(s);

  core state;
  state.on_inventory({{5, "aa", 1}}, {}, "10");
  actions a = state.on_started();
  CHECK(a.write && a.write->entries.size() == 1);
  CHECK(c.patch_status(*a.write, std::nullopt) == write_result::conflict);

  auto i = c.get();
  CHECK(i.has_value() && i->resource_version == "11");
  a = state.on_inventory(i->spec, i->status, i->resource_version);
  CHECK(!a.write);
  std::lock_guard<std::mutex> lock(m);
  CHECK(stored["status"]["entries"].empty());
}

static void watch_sees_changes()
{
  server s([](int fd, const http_request& r) {
    CHECK(r.target.find("fieldSelector=metadata.name%3Dnode-a") != std::string::npos);
    if (!is_watch(r)) {
      return server::reply(fd, 200, list_of("20", {inventory("12", {spec_json(5, "aa", 1)})}));
    }
    // The watch continues from the version of the list, not of the item.
    CHECK(r.target.find("resourceVersion=20") != std::string::npos);
    server::start_stream(fd);
    // An event may arrive in pieces.
    const std::string e = event("MODIFIED", inventory("21", {spec_json(5, "aa", 1), spec_json(6, "bb", 1)}));
    server::write(fd, e.substr(0, 30));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    server::write(fd, e.substr(30));
  });
  auto seen = watch_changes(s, 2);
  CHECK(seen[0] && seen[0]->resource_version == "12" && seen[0]->spec.size() == 1);
  CHECK(seen[1] && seen[1]->resource_version == "21" && seen[1]->spec.size() == 2);
}

static void watch_sees_delete()
{
  server s([](int fd, const http_request& r) {
    const json i = inventory("12", {spec_json(5, "aa", 1)});
    if (!is_watch(r)) {
      return server::reply(fd, 200, list_of("12", {i}));
    }
    server::start_stream(fd);
    server::write(fd, event("DELETED", i));
  });
  auto seen = watch_changes(s, 2);
  CHECK(seen[0].has_value());
  CHECK(!seen[1].has_value());
}

static void watch_lists_again_when_expired()
{
  std::atomic<int> lists{0};
  server           s([&](int fd, const http_request& r) {
    if (!is_watch(r)) {
      // Deleted between the first watch and the second list.
      return server::reply(fd, 200, ++lists == 1 ? list_of("12", {inventory("12", json::array())})
                                                 : list_of("15", json::array()));
    }
    server::start_stream(fd);
    server::write(fd, event("ERROR", {{"kind", "Status"}, {"code", 410}}));
  });
  auto seen = watch_changes(s, 2);
  CHECK(lists == 2);
  CHECK(seen[0].has_value());
  CHECK(!seen[1].has_value());
}

// Taking an API failure for a deletion would withdraw every dApp of the node.
static void watch_does_not_report_failures_as_delete()
{
  std::atomic<int> requests{0};
  server           s([&](int fd, const http_request&) {
    switch (++requests) {
      case 1:
        return server::reply(fd, 500, "{}");
      case 2:
        return server::reply(fd, 200, "not json");
      default:
        return server::reply(fd, 200, list_of("12", {inventory("12", json::array())}));
    }
  });
  auto seen = watch_changes(s, 1);
  CHECK(requests == 3);
  CHECK(seen[0].has_value());
}

static void watch_stops_while_idle()
{
  std::atomic<bool> done{false}, watching{false}, stop{false};
  server            s([&](int fd, const http_request& r) {
    if (!is_watch(r)) {
      return server::reply(fd, 200, list_of("12", {inventory("12", json::array())}));
    }
    server::start_stream(fd);
    watching = true;
    while (!done) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  });
  std::thread t([&] { client(s).watch([](std::optional<inventory_snapshot>) {}, stop); });
  for (int i = 0; i < 500 && !watching; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(watching);
  const auto start = std::chrono::steady_clock::now();
  stop             = true;
  t.join();
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(3));
  done = true;
}

// Runs all tests, or the one named in the argument.
int main(int argc, char** argv)
{
#define RUN(test)                                                                                                      \
  if (argc < 2 || std::strcmp(argv[1], #test) == 0) {                                                                  \
    std::fprintf(stderr, "== %s\n", #test);                                                                            \
    test();                                                                                                            \
  }
  RUN(get_parses_inventory);
  RUN(get_accepts_empty_inventory);
  RUN(token_is_read_for_every_request);
  RUN(patch_carries_resource_version);
  RUN(patch_carries_e2_node_id_and_empty_list);
  RUN(patch_failure_is_an_error);
  RUN(conflict_rereads_and_drops_stale_write);
  RUN(watch_sees_changes);
  RUN(watch_sees_delete);
  RUN(watch_lists_again_when_expired);
  RUN(watch_does_not_report_failures_as_delete);
  RUN(watch_stops_while_idle);
  std::fprintf(stderr, "kube tests passed\n");
}
