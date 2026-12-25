#include "kube.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <curl/curl.h>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <thread>

using json = nlohmann::json;

namespace {

// Called with each part of the response body. Returns false to end the request.
using body_sink = std::function<bool(const char* data, size_t size)>;

struct request {
  std::string              method;
  std::string              url;
  std::string              body;
  long                     timeout_s = 5;
  const std::atomic<bool>* stop      = nullptr; // ends the request once true
};

} // namespace

static size_t on_body(char* data, size_t, size_t size, void* sink)
{
  return (*static_cast<body_sink*>(sink))(data, size) ? size : 0;
}

static int on_progress(void* stop, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
  return static_cast<const std::atomic<bool>*>(stop)->load() ? 1 : 0;
}

// Returns the HTTP status, or 0 if the request failed. The sink gets the body of a success (below 400) only.
static long perform(const request& r, const std::string& token_file, const std::string& ca_file, body_sink sink)
{
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
  if (!curl) {
    return 0;
  }
  curl_slist* list = nullptr;
  if (!token_file.empty()) {
    std::string token;
    std::ifstream(token_file) >> token;
    list = curl_slist_append(list, ("Authorization: Bearer " + token).c_str());
  }
  if (!r.body.empty()) {
    list = curl_slist_append(list, "Content-Type: application/merge-patch+json");
    curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, r.body.c_str());
  }
  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(list, curl_slist_free_all);

  curl_easy_setopt(curl.get(), CURLOPT_URL, r.url.c_str());
  curl_easy_setopt(curl.get(), CURLOPT_CUSTOMREQUEST, r.method.c_str());
  curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
  curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
  curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 5L);
  curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, r.timeout_s);
  curl_easy_setopt(curl.get(), CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(curl.get(), CURLOPT_TCP_KEEPIDLE, 10L);
  curl_easy_setopt(curl.get(), CURLOPT_TCP_KEEPINTVL, 5L);
  if (!ca_file.empty()) {
    curl_easy_setopt(curl.get(), CURLOPT_CAINFO, ca_file.c_str());
  }
  curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, on_body);
  curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &sink);
  if (r.stop != nullptr) {
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, r.stop);
    curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
  }

  const CURLcode result = curl_easy_perform(curl.get());
  long           status = 0;
  curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
  if (result == CURLE_OK || result == CURLE_HTTP_RETURNED_ERROR) {
    if (status >= 400) {
      std::fprintf(stderr, "DappInventory %s: HTTP %ld\n", r.method.c_str(), status);
    }
    return status;
  }
  // The sink or stop ended the request on purpose.
  if (result != CURLE_WRITE_ERROR && result != CURLE_ABORTED_BY_CALLBACK) {
    std::fprintf(stderr, "DappInventory %s: %s\n", r.method.c_str(), curl_easy_strerror(result));
  }
  return 0;
}

// Throws json::exception if the object is not a DappInventory.
static inventory_snapshot parse_inventory(const json& object)
{
  inventory_snapshot i;
  i.resource_version = object.at("metadata").at("resourceVersion").get<std::string>();
  // ORCA omits empty entries, and status is absent until the first write.
  const json spec   = object.value("spec", json::object());
  const json status = object.value("status", json::object());
  for (const json& e : spec.value("entries", json::array())) {
    i.spec.push_back({e.at("dappId").get<uint32_t>(),
                      e.at("tokenHash").get<std::string>(),
                      e.at("generation").get<int64_t>()});
  }
  for (const json& e : status.value("entries", json::array())) {
    i.status.push_back({e.at("dappId").get<uint32_t>(),
                        e.at("generation").get<int64_t>(),
                        e.at("registered").get<bool>(),
                        e.at("advertised").get<bool>()});
  }
  i.e2_node_id = status.value("e2NodeId", "");
  return i;
}

kube_inventory::kube_inventory(std::string api_base,
                               std::string token_file_,
                               std::string ca_file_,
                               std::string node_name_) :
  collection_url(std::move(api_base) + "/apis/cache.orca.com/v1alpha1/dappinventories"),
  token_file(std::move(token_file_)),
  ca_file(std::move(ca_file_)),
  node_name(std::move(node_name_))
{
}

std::optional<inventory_snapshot> kube_inventory::get()
{
  std::string body;
  const long  status =
      perform({"GET", collection_url + "/" + node_name, ""}, token_file, ca_file, [&](const char* data, size_t size) {
        body.append(data, size);
        return true;
      });
  if (status != 200) {
    return std::nullopt;
  }
  try {
    return parse_inventory(json::parse(body));
  } catch (const json::exception& e) {
    std::fprintf(stderr, "Invalid DappInventory: %s\n", e.what());
    return std::nullopt;
  }
}

void kube_inventory::watch(std::function<void(std::optional<inventory_snapshot>)> on_change, std::atomic<bool>& stop)
{
  const std::string selector = collection_url + "?fieldSelector=metadata.name%3D" + node_name;

  // Returns the version to watch from, or nullopt on failure.
  auto list = [&]() -> std::optional<std::string> {
    std::string body;
    const long  status = perform({"GET", selector, "", 5, &stop}, token_file, ca_file, [&](const char* data, size_t size) {
      body.append(data, size);
      return true;
    });
    if (status != 200) {
      return std::nullopt;
    }
    std::optional<inventory_snapshot> inventory;
    std::string                       version;
    try {
      const json parsed = json::parse(body);
      version           = parsed.at("metadata").at("resourceVersion").get<std::string>();
      const json& items = parsed.at("items");
      if (!items.empty()) {
        inventory = parse_inventory(items.at(0));
      }
    } catch (const json::exception& e) {
      std::fprintf(stderr, "Invalid DappInventory list: %s\n", e.what());
      return std::nullopt;
    }
    on_change(std::move(inventory));
    return version;
  };

  // Returns false to end the watch and list again.
  auto handle_event = [&](const std::string& line) {
    std::optional<inventory_snapshot> inventory;
    try {
      const json        event = json::parse(line);
      const std::string type  = event.at("type").get<std::string>();
      if (type == "ADDED" || type == "MODIFIED") {
        inventory = parse_inventory(event.at("object"));
      } else if (type != "DELETED") {
        // ERROR, usually 410: the version is too old to watch from.
        return false;
      }
    } catch (const json::exception& e) {
      std::fprintf(stderr, "Invalid DappInventory event: %s\n", e.what());
      return false;
    }
    on_change(std::move(inventory));
    return !stop;
  };

  for (unsigned backoff = 1; !stop; backoff = std::min(backoff * 2, 10U)) {
    if (const auto version = list(); version && !stop) {
      backoff = 1;
      std::string pending;
      // The API server ends the watch after timeoutSeconds. The client limit only covers a server that does not.
      perform({"GET", selector + "&watch=true&timeoutSeconds=300&resourceVersion=" + *version, "", 330, &stop},
              token_file,
              ca_file,
              [&](const char* data, size_t size) {
                pending.append(data, size);
                for (size_t end; (end = pending.find('\n')) != std::string::npos; pending.erase(0, end + 1)) {
                  if (!handle_event(pending.substr(0, end))) {
                    return false;
                  }
                }
                return true;
              });
    }
    for (unsigned i = 0; i < backoff * 10 && !stop; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
}

write_result kube_inventory::patch_status(const status_write& write, const std::optional<std::string>& e2_node_id)
{
  // Without a version the API server would apply the patch to whatever is stored.
  if (write.based_on_resource_version.empty()) {
    return write_result::error;
  }
  json entries = json::array();
  for (const auto& e : write.entries) {
    entries.push_back({{"dappId", e.dapp_id},
                       {"generation", e.generation},
                       {"registered", e.registered},
                       {"advertised", e.advertised}});
  }
  json patch;
  patch["metadata"]["resourceVersion"] = write.based_on_resource_version;
  patch["status"]["entries"]           = std::move(entries);
  if (e2_node_id) {
    patch["status"]["e2NodeId"] = *e2_node_id;
  }
  const long status = perform({"PATCH", collection_url + "/" + node_name + "/status", patch.dump()},
                              token_file,
                              ca_file,
                              [](const char*, size_t) { return true; });
  if (status == 409) {
    return write_result::conflict;
  }
  return status == 200 ? write_result::ok : write_result::error;
}
