#include "core.h"
#include "e2sm_dapp_definition.h"
#include "protocol.h"

// Revisions go from 1 to max_revision and start over, as in the hook.
static constexpr unsigned max_revision = 4095;

static std::string dapp_line(const char* event, uint32_t id)
{
  return std::string("event=") + event + " dapp=" + std::to_string(id);
}

static const char* yes(bool b)
{
  return b ? "true" : "false";
}

actions core::on_inventory(std::vector<spec_entry> new_spec, std::vector<status_entry> status, std::string rv)
{
  actions out;
  spec.clear();
  for (auto& e : new_spec) {
    spec[e.dapp_id] = std::move(e);
  }
  observed.clear();
  for (const auto& e : status) {
    observed[e.dapp_id] = e;
  }
  written          = observed;
  resource_version = std::move(rv);
  // A session whose ID left the spec or whose generation was superseded no longer counts.
  for (auto it = sessions.begin(); it != sessions.end();) {
    auto s = spec.find(it->first);
    if (s != spec.end() && s->second.generation == it->second.generation) {
      ++it;
      continue;
    }
    out.release_dapps.push_back(it->first);
    out.log.push_back(dapp_line("released", it->first) + (s == spec.end() ? " reason=removed" : " reason=rotated"));
    it = sessions.erase(it);
  }
  step(out);
  return out;
}

std::optional<uint32_t> core::validate_setup(const std::string& token_sha256_hex, int64_t& generation_out) const
{
  for (const auto& [id, e] : spec) {
    // Rule 1: the status entry must exist before the setup is accepted.
    if (e.token_hash == token_sha256_hex && observed.count(id) != 0) {
      generation_out = e.generation;
      return id;
    }
  }
  return std::nullopt;
}

actions core::on_setup_accepted(uint32_t id, int64_t generation)
{
  actions out;
  auto    s = spec.find(id);
  if (s == spec.end() || s->second.generation != generation) {
    out.release_dapps.push_back(id);
    out.log.push_back(dapp_line("released", id) + " reason=stale");
    return out;
  }
  auto it = sessions.find(id);
  if (it != sessions.end() && it->second.generation == generation) {
    it->second.replace_fns = true;
    it->second.setup       = ++setups;
    out.expire_setup       = setups;
  } else {
    sessions[id] = {generation, {}, false, 0};
  }
  out.log.push_back(dapp_line("setup_accepted", id) + " generation=" + std::to_string(generation));
  step(out);
  return out;
}

actions core::on_setup_expired(uint64_t setup)
{
  actions out;
  for (auto& [id, s] : sessions) {
    if (s.setup == setup && s.replace_fns) {
      s.fns.clear();
      s.replace_fns = false;
      out.log.push_back(dapp_line("subscription_expired", id));
    }
  }
  step(out);
  return out;
}

actions core::on_subscribed(uint32_t id, uint32_t fn)
{
  actions out;
  auto    it = sessions.find(id);
  if (it == sessions.end()) {
    return out;
  }
  if (it->second.replace_fns) {
    it->second.fns.clear();
    it->second.replace_fns = false;
  }
  it->second.fns.insert(fn);
  out.log.push_back(dapp_line("subscribed", id) + " fn=" + std::to_string(fn));
  step(out);
  return out;
}

actions core::on_unsubscribed(uint32_t id, uint32_t fn)
{
  actions out;
  auto    it = sessions.find(id);
  if (it == sessions.end()) {
    return out;
  }
  it->second.fns.erase(fn);
  out.log.push_back(dapp_line("unsubscribed", id) + " fn=" + std::to_string(fn));
  step(out);
  return out;
}

actions core::on_gone(uint32_t id, bool timed_out)
{
  actions out;
  if (sessions.erase(id) == 0) {
    return out;
  }
  out.log.push_back(dapp_line(timed_out ? "heartbeat_timeout" : "released", id));
  step(out);
  return out;
}

actions core::on_hook_connected()
{
  actions out;
  connected   = true;
  ric_unknown = true;
  // A new connection may face a restarted hook whose revisions start over.
  confirmed_revision.reset();
  sent_revision.reset();
  send(out, {});
  out.register_definition = std::move(out.modify_definition);
  out.modify_definition.reset();
  step(out);
  return out;
}

actions core::on_hook_disconnected()
{
  actions out;
  connected = false;
  in_flight = false;
  step(out);
  return out;
}

actions core::on_result(uint8_t outcome, uint16_t revision)
{
  actions out;
  // Pending does not end the request: the hook sends another Result once the RIC answers (Time To Wait), or a Resynced
  // after the next E2 Setup.
  if (!connected || outcome == protocol::pending) {
    return out;
  }
  if (outcome == protocol::confirmed) {
    ric_has(revision);
  } else if (in_flight) {
    in_flight = false;
  } else {
    return out;
  }
  step(out);
  return out;
}

actions core::on_resynced(uint16_t revision)
{
  actions out;
  ric_has(revision);
  step(out);
  return out;
}

void core::ric_has(uint16_t revision)
{
  ric_known = true;
  // The RIC still holds what it held, and the answer to the request in flight, if any, is still to come.
  if (revision == confirmed_revision && !(in_flight && revision == sent_revision)) {
    return;
  }
  // Older than the request in flight: a definition the RIC rejected before and took from an E2 Setup. Its content is no
  // longer known here.
  if (in_flight && sent_revision) {
    const unsigned behind = (*sent_revision + max_revision - revision) % max_revision;
    if (behind != 0 && behind < max_revision / 2) {
      ric_unknown = true;
      return;
    }
  }
  // Also taken if it is ahead of the count, which then continues from it: the hook stores nothing newer than "sent".
  confirmed          = sent;
  confirmed_revision = revision;
  sent_revision      = revision;
  in_flight          = false;
  ric_unknown        = false;
}

actions core::on_lost()
{
  actions out;
  ric_known = false;
  step(out);
  return out;
}

actions core::on_started()
{
  actions out;
  started = true;
  step(out);
  return out;
}

core::dapp_list core::wanted() const
{
  dapp_list list;
  for (const auto& [id, s] : sessions) {
    if (!s.fns.empty()) {
      list[id] = {s.generation, s.fns};
    }
  }
  return list;
}

std::string core::ric_state() const
{
  if (!ric_known) {
    return " reason=lost";
  }
  if (ric_unknown) {
    return " reason=unknown";
  }
  return confirmed_revision ? " revision=" + std::to_string(*confirmed_revision) : " reason=start";
}

void core::send(actions& out, const dapp_list& previous)
{
  const dapp_list                want = wanted();
  std::vector<dapp_subscription> dapps;
  for (const auto& [id, l] : want) {
    dapps.push_back({id, {l.fns.begin(), l.fns.end()}});
    auto old = previous.find(id);
    if (old == previous.end() || !(old->second == l)) {
      out.log.push_back(dapp_line("advertise_sent", id) + " listed=true");
    }
  }
  for (const auto& [id, l] : previous) {
    if (want.count(id) == 0) {
      out.log.push_back(dapp_line("advertise_sent", id) + " listed=false");
    }
  }
  out.modify_definition = encode_e2sm_dapp_ran_function_definition(dapps);
  sent                  = want;
  in_flight             = true;
  if (sent_revision) {
    sent_revision = *sent_revision % max_revision + 1;
  }
}

void core::step(actions& out)
{
  if (!started) {
    return;
  }

  if (connected && !in_flight && wanted() != sent) {
    send(out, sent);
  }

  // The status the core stands for. Spec IDs first, then entries left over from IDs no longer in the spec.
  std::map<uint32_t, status_entry> next;
  for (const auto& [id, e] : spec) {
    auto s    = sessions.find(id);
    auto held = confirmed.find(id);
    next[id]  = {id,
                 e.generation,
                 s != sessions.end(),
                 ric_holds(id) && held->second.generation == e.generation};
  }
  // The RIC may hold a withdrawn dApp while its content is unknown or E2 is down, so the entry stays (rule 2).
  for (const auto& [id, e] : written) {
    if (spec.count(id) == 0 && (ric_unknown || sent.count(id) != 0 || confirmed.count(id) != 0)) {
      next[id] = {id, e.generation, false, ric_holds(id)};
    }
  }
  if (next == written) {
    return;
  }

  status_write w;
  w.based_on_resource_version = resource_version;
  for (const auto& [id, e] : next) {
    w.entries.push_back(e);
    auto old = written.find(id);
    if (old == written.end() || !(old->second == e)) {
      w.log.push_back(dapp_line("status_written", id) + " generation=" + std::to_string(e.generation) +
                      " registered=" + yes(e.registered) + " advertised=" + yes(e.advertised));
    }
    // advertised and withdrawn mark the moments the RIC is known to hold the dApp or not.
    const bool was = old != written.end() && old->second.advertised;
    if (e.advertised != was) {
      out.log.push_back(dapp_line(e.advertised ? "advertised" : "withdrawn", id) +
                        ric_state());
    }
  }
  for (const auto& [id, e] : written) {
    if (next.count(id) == 0) {
      w.log.push_back(dapp_line("status_written", id) + " removed=true");
      if (e.advertised) {
        out.log.push_back(dapp_line("withdrawn", id) + ric_state());
      }
    }
  }
  written   = next;
  out.write = std::move(w);
}
