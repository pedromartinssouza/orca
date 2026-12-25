// Decision core of the Gateway: which dApps the E2SM-DAPP RAN Function Definition lists and what DappInventory status
// says about them. No I/O, no threads, no clock reads. The event loop feeds it events and carries out the returned
// actions: it sends every modify_definition to the hook and reports its Result, it applies every status write as a patch
// conditional on based_on_resource_version, it releases the listed E3 sessions, and it logs each line with a timestamp.
//
// Model:
// - A dApp is listed when it is in the spec, has a session accepted for its current spec generation that has not ended,
//   and is subscribed to at least one E3 RAN function. The listed content is the dApp ID, the generation it was accepted
//   under and its functions.
// - "sent" is the last definition sent in a Register or Modify. The hook stores it at once and gives it the next
//   revision, so after a confirmed Result the RIC holds "sent". A rejected Result leaves the RIC on what it held before.
//   A pending Result does not end the request: a later Result (after a RIC Time To Wait), a Resynced (after an E2
//   Setup, which gives the RIC "sent") or a disconnection does. Each hook connection starts with a Register
//   (on_hook_connected); Modify goes out only while connected.
// - A confirmed Result is not always the answer to the request in flight: after an E2 Setup the hook reports the revision
//   the RIC holds, which may cross a Modify on the socket. So the core counts revisions as the hook does and credits
//   "sent" only at its own revision. A confirmed Result and a Resynced say the same and share that rule.
// - Until a Register or Modify is confirmed, the RIC content is unknown (it may still list a previous pod's dApps
//   within the DU grace): nothing counts as advertised and no withdrawn entry is removed. After Lost nothing counts as
//   advertised either, but entries the RIC held stay until a Resynced or confirmed revision without them.
// - At most one Modify is in flight. Changes during the flight wait for its Result and then go out as one Modify.
// - The status reports, for each spec ID, the spec generation, registered (a session for that generation) and advertised
//   (the RIC holds the dApp under that generation, known from a confirmed Result or a Resynced). A status entry whose ID
//   left the spec stays, with registered false, until neither "sent" nor the last confirmed content lists it and the
//   RIC content is known (rules 2 and 3).
// - Nothing is sent or written before on_started. on_started acts on the inventory seen so far, so its first write sets
//   registered and advertised to false on every entry (rule 5).
//
// Choices the spec leaves open:
// - Rule 1: on_inventory writes an entry (registered false) for every spec ID that has none, and validate_setup accepts
//   a token only once that entry shows up in the observed status. A setup that arrives earlier is rejected and the dApp
//   retries.
// - A new setup for a dApp that already has a session under the same generation keeps its functions until the new
//   session subscribes for the first time, and then starts from that function. The RIC list does not flap when a dApp
//   reconnects before its old session times out. If the new session does not subscribe within the heartbeat timeout, the
//   old functions go (on_setup_expired): by then the old session would have timed out too.
// - Subscription events for a dApp without a current session are ignored (libe3 may deliver them after the session
//   ended).
// - A setup accepted under a generation that is no longer the spec generation, or for an ID no longer in the spec, is
//   released at once.
// - A rejected Result is not retried with the same content: the next Modify goes out when the listed content changes
//   again, or the RIC catches up through Resynced after an E2 Setup.
// - Revisions are forgotten on each hook connection, so a restarted hook reusing a revision cannot revive old content.
//   The first confirmation then sets the count. If an update of the previous connection was still running, that first
//   confirmation is its answer, not the Register's, and "sent" is credited early, until the next confirmation. Closing
//   that gap needs the hook to report the stored revision.
// - status_written lines travel inside the status_write, so the event loop logs them only if the write succeeds.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

struct spec_entry {
  uint32_t    dapp_id = 0;
  std::string token_hash; // SHA-256 of the token, lowercase hex
  int64_t     generation = 0;
};

struct status_entry {
  uint32_t dapp_id    = 0;
  int64_t  generation = 0;
  bool     registered = false;
  bool     advertised = false;
  bool operator==(const status_entry& o) const
  {
    return dapp_id == o.dapp_id && generation == o.generation && registered == o.registered &&
           advertised == o.advertised;
  }
};

// The whole status list, ordered by ID. An entry left out is removed.
struct status_write {
  std::vector<status_entry> entries;
  std::string               based_on_resource_version;
  std::vector<std::string>  log; // status_written lines, to log once the write succeeded
};

struct actions {
  std::optional<status_write>         write;
  std::optional<std::vector<uint8_t>> modify_definition;
  std::optional<std::vector<uint8_t>> register_definition; // only from on_hook_connected
  std::vector<uint32_t>               release_dapps;
  std::vector<std::string>            log;
  std::optional<uint64_t>             expire_setup; // call on_setup_expired with it after the heartbeat timeout
};

class core
{
public:
  // The DappInventory as listed or watched.
  actions on_inventory(std::vector<spec_entry> spec, std::vector<status_entry> status, std::string resource_version);
  // Returns the dApp ID of the token and its spec generation, or nullopt to reject the setup.
  std::optional<uint32_t> validate_setup(const std::string& token_sha256_hex, int64_t& generation_out) const;
  actions on_setup_accepted(uint32_t id, int64_t generation);
  // The heartbeat timeout has passed since the setup that returned this expire_setup.
  actions on_setup_expired(uint64_t setup);
  actions on_subscribed(uint32_t id, uint32_t fn);
  actions on_unsubscribed(uint32_t id, uint32_t fn);
  // The session ended: heartbeat timeout or release by the dApp.
  actions on_gone(uint32_t id, bool timed_out = false);
  // A new connection to the hook. Returns the Register definition, which becomes the request in flight.
  actions on_hook_connected();
  // The connection ended: no Result comes for the request in flight.
  actions on_hook_disconnected();
  // Result for the RAN Function, a protocol::outcome value. Pending keeps the request in flight.
  actions on_result(uint8_t outcome, uint16_t revision);
  actions on_resynced(uint16_t revision);
  actions on_lost();
  // The Gateway may act from now on (rule 5).
  actions on_started();

private:
  struct listing {
    int64_t            generation = 0;
    std::set<uint32_t> fns;
    bool operator==(const listing& o) const { return generation == o.generation && fns == o.fns; }
  };
  using dapp_list = std::map<uint32_t, listing>;

  struct session {
    int64_t            generation = 0;
    std::set<uint32_t> fns;
    bool               replace_fns = false; // the next subscription starts a new function set
    uint64_t           setup       = 0;     // number of the setup that replaced the previous session
  };

  void      step(actions& out);
  void      ric_has(uint16_t revision); // the RIC confirmed this revision
  dapp_list wanted() const;
  std::string ric_state() const; // log suffix: what the RIC holds
  void      send(actions& out, const dapp_list& previous); // sends wanted() as the request in flight
  // True if the RIC is known to hold the dApp now.
  bool ric_holds(uint32_t id) const { return ric_known && !ric_unknown && confirmed.count(id) != 0; }

  bool                                   started = false;
  std::map<uint32_t, spec_entry>         spec;
  std::map<uint32_t, status_entry>       observed; // status as last read
  std::map<uint32_t, status_entry>       written;  // status as last read or written
  std::string                            resource_version;
  std::map<uint32_t, session>            sessions;
  dapp_list                              sent;      // content of the last Modify
  dapp_list                              confirmed; // content the RIC holds at confirmed_revision
  std::optional<uint16_t>                confirmed_revision;
  std::optional<uint16_t>                sent_revision; // the hook's revision of "sent", if known
  uint64_t                               setups = 0;
  bool ric_known   = true;  // false between Lost and the next Resynced or confirmation (E2 down)
  bool ric_unknown = true;  // the RIC may hold content not known here: from the start or a hook connection until the
                            // Register's confirmation (an old pod's dApps, for example)
  bool connected   = false; // to the hook
  bool in_flight   = false; // a Register or Modify waits for its Result
};
