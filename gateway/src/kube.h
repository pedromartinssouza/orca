// Access to the DappInventory of this node through the Kubernetes API: read, watch and conditional status writes.
#pragma once

#include "core.h"

#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <vector>

struct inventory_snapshot {
  std::vector<spec_entry>   spec;
  std::vector<status_entry> status;
  std::string               resource_version;
  std::string               e2_node_id; // status.e2NodeId, empty if not set
};

enum class write_result { ok, conflict, error };

// The methods may run on different threads at the same time: each request has its own connection.
class kube_inventory
{
public:
  // The token file is read for every request because the kubelet rotates the ServiceAccount token. An empty token_file
  // sends no token, an empty ca_file uses the system CAs.
  kube_inventory(std::string api_base, std::string token_file, std::string ca_file, std::string node_name);

  // Returns nullopt if the inventory does not exist or could not be read. Do not take it for a deletion: only watch
  // reports those.
  std::optional<inventory_snapshot> get();

  // Lists and watches until stop, which it notices within about a second. Calls on_change with the inventory after
  // every list and change, and with nullopt if the inventory does not exist. An API failure is never reported as a
  // deletion: watch lists again after a backoff of 1 s to 10 s.
  void watch(std::function<void(std::optional<inventory_snapshot>)> on_change, std::atomic<bool>& stop);

  // Replaces the status entries, and status.e2NodeId if given, provided the inventory is still at
  // based_on_resource_version. After a conflict call get() and feed the snapshot to core::on_inventory, which returns
  // the write to do instead, if any. Never repeat the old write: it may bring back an entry whose ID left the spec.
  write_result patch_status(const status_write& write, const std::optional<std::string>& e2_node_id);

private:
  std::string collection_url;
  std::string token_file;
  std::string ca_file;
  std::string node_name;
};
