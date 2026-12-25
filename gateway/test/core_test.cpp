// Tests of the Gateway decision core: the dApp list in the definition and the DappInventory status contract.

#include "core.h"
#include "e2sm_dapp_definition.h"
#include "protocol.h"

#include <cstdio>
#include <cstdlib>

#define CHECK(cond)                                                                                                    \
  do {                                                                                                                 \
    if (!(cond)) {                                                                                                     \
      std::fprintf(stderr, "%s:%d: %s: CHECK(%s) failed\n", __FILE__, __LINE__, __func__, #cond);                      \
      std::exit(1);                                                                                                    \
    }                                                                                                                  \
  } while (0)

using ids = std::vector<uint32_t>;

static std::vector<uint8_t> def(const std::vector<dapp_subscription>& dapps)
{
  return encode_e2sm_dapp_ran_function_definition(dapps);
}

static std::vector<spec_entry> spec_of(const ids& list, int64_t generation = 1)
{
  std::vector<spec_entry> spec;
  for (uint32_t id : list) {
    spec.push_back({id, "hash" + std::to_string(id) + "g" + std::to_string(generation), generation});
  }
  return spec;
}

static std::vector<status_entry> status_of(const ids& list)
{
  std::vector<status_entry> status;
  for (uint32_t id : list) {
    status.push_back({id, 1, false, false});
  }
  return status;
}

// Returns the entry of the ID in the write, or nullptr.
static const status_entry* entry(const actions& a, uint32_t id)
{
  CHECK(a.write.has_value());
  for (const auto& e : a.write->entries) {
    if (e.dapp_id == id) {
      return &e;
    }
  }
  return nullptr;
}

static bool is(const status_entry* e, int64_t generation, bool registered, bool advertised)
{
  return e != nullptr && e->generation == generation && e->registered == registered && e->advertised == advertised;
}

// A started core with the IDs in the spec and in the status (generation 1), and nothing accepted. The hook is connected
// and its Register confirmed at revision 1.
static core started(const ids& list)
{
  core c;
  c.on_inventory(spec_of(list), status_of(list), "1");
  c.on_started();
  CHECK(c.on_hook_connected().register_definition == def({}));
  c.on_result(protocol::confirmed, 1);
  return c;
}

// A started core with the IDs set up, subscribed to function 1 and advertised. rev is the last confirmed revision.
static core advertised(const ids& list, uint16_t& rev)
{
  core c = started(list);
  for (uint32_t id : list) {
    c.on_setup_accepted(id, 1);
  }
  bool sent = false;
  for (uint32_t id : list) {
    sent = c.on_subscribed(id, 1).modify_definition.has_value() || sent;
  }
  CHECK(sent);
  rev = 1;
  while (c.on_result(protocol::confirmed, ++rev).modify_definition) {
  }
  return c;
}

static void advertise_after_setup_and_subscription()
{
  core    c = started({5});
  actions a = c.on_setup_accepted(5, 1);
  CHECK(is(entry(a, 5), 1, true, false));
  CHECK(!a.modify_definition);
  a = c.on_subscribed(5, 1);
  CHECK(a.modify_definition == def({{5, {1}}}));
  CHECK(!a.write);
  a = c.on_result(protocol::confirmed, 2);
  CHECK(is(entry(a, 5), 1, true, true));
  CHECK(!a.modify_definition);
}

static void no_advertise_without_subscription()
{
  core c = started({5});
  CHECK(!c.on_setup_accepted(5, 1).modify_definition);
  CHECK(!c.on_result(protocol::confirmed, 1).modify_definition);
  CHECK(!c.on_inventory(spec_of({5}), {{5, 1, true, false}}, "2").modify_definition);
  CHECK(!c.on_resynced(1).modify_definition);
}

static void rejected_modify_keeps_advertised_false()
{
  core c = started({5});
  c.on_setup_accepted(5, 1);
  CHECK(c.on_subscribed(5, 1).modify_definition);
  actions a = c.on_result(protocol::rejected, 1);
  CHECK(!a.modify_definition);
  CHECK(!a.write || is(entry(a, 5), 1, true, false));
  // The entry is still there at the next level-based pass.
  a = c.on_inventory(spec_of({5}), {}, "2");
  CHECK(is(entry(a, 5), 1, true, false));
}

static void lost_clears_advertised()
{
  uint16_t rev;
  core     c = advertised({5}, rev);
  actions  a = c.on_lost();
  CHECK(is(entry(a, 5), 1, true, false));
  CHECK(!a.modify_definition);
  a = c.on_resynced(rev);
  CHECK(is(entry(a, 5), 1, true, true));
  CHECK(!a.modify_definition);
}

static void withdraw_on_spec_removal()
{
  uint16_t rev;
  core     c = advertised({5}, rev);
  actions  a = c.on_inventory({}, {{5, 1, true, true}}, "7");
  CHECK(a.modify_definition == def({}));
  CHECK(a.release_dapps == ids{5});
  CHECK(is(entry(a, 5), 1, false, true));
  // Rule 2: the entry stays until a confirmed revision without the dApp.
  a = c.on_inventory({}, {{5, 1, false, true}}, "8");
  CHECK(!a.write && !a.modify_definition);
  a = c.on_result(protocol::confirmed, rev + 1);
  CHECK(a.write && a.write->entries.empty());
}

// Rule 2 with an add still in flight: the entry stays through the add and the withdrawal that follows it.
static void withdraw_cancels_add_in_flight()
{
  core c = started({5});
  c.on_setup_accepted(5, 1);
  CHECK(c.on_subscribed(5, 1).modify_definition == def({{5, {1}}}));
  actions a = c.on_inventory({}, {{5, 1, true, false}}, "2");
  CHECK(!a.modify_definition);
  CHECK(is(entry(a, 5), 1, false, false));
  a = c.on_result(protocol::confirmed, 2);
  CHECK(a.modify_definition == def({}));
  CHECK(is(entry(a, 5), 1, false, true));
  a = c.on_result(protocol::confirmed, 3);
  CHECK(a.write && a.write->entries.empty());
}

static void orphan_status_entry_removed()
{
  core    c = started({5});
  actions a = c.on_inventory(spec_of({5}), status_of({5, 9}), "3");
  CHECK(a.write && a.write->entries.size() == 1);
  CHECK(is(entry(a, 5), 1, false, false));
  CHECK(!a.modify_definition);
}

// At start the RIC may still list a previous pod's dApps, so an orphan stays until a Register without it is confirmed.
static void orphan_kept_until_register_confirmed()
{
  core c;
  c.on_inventory(spec_of({5}), {{5, 1, false, false}, {9, 1, true, true}}, "3");
  actions a = c.on_started();
  CHECK(is(entry(a, 9), 1, false, false));
  a = c.on_hook_connected();
  CHECK(a.register_definition == def({}) && !a.modify_definition && !a.write);
  CHECK(!c.on_result(protocol::rejected, 0).write);
  CHECK(!c.on_hook_connected().write);
  a = c.on_result(protocol::confirmed, 1);
  CHECK(a.write && a.write->entries.size() == 1);
  CHECK(is(entry(a, 5), 1, false, false));
}

static void register_result_is_not_modify_confirmation()
{
  core c;
  c.on_inventory(spec_of({5}), status_of({5}), "1");
  c.on_started();
  CHECK(c.on_hook_connected().register_definition == def({}));
  c.on_setup_accepted(5, 1);
  CHECK(!c.on_subscribed(5, 1).modify_definition);
  actions a = c.on_result(protocol::confirmed, 1);
  CHECK(a.modify_definition == def({{5, {1}}}));
  CHECK(!a.write || is(entry(a, 5), 1, true, false));
  a = c.on_result(protocol::confirmed, 2);
  CHECK(is(entry(a, 5), 1, true, true));
}

static void disconnect_with_modify_in_flight_recovers()
{
  core c = started({5});
  c.on_setup_accepted(5, 1);
  CHECK(c.on_subscribed(5, 1).modify_definition);
  actions a = c.on_hook_disconnected();
  CHECK(!a.modify_definition);
  // No Modify without a connection, and a late Result for nothing in flight is ignored.
  CHECK(!c.on_subscribed(5, 2).modify_definition);
  a = c.on_result(protocol::confirmed, 2);
  CHECK(!a.write && !a.modify_definition);
  a = c.on_hook_connected();
  CHECK(a.register_definition == def({{5, {1, 2}}}) && !a.modify_definition);
  a = c.on_result(protocol::confirmed, 1);
  CHECK(is(entry(a, 5), 1, true, true));
  CHECK(!a.modify_definition);
  // After a reconnection nothing counts as advertised until the new Register is confirmed.
  c.on_hook_disconnected();
  a = c.on_hook_connected();
  CHECK(is(entry(a, 5), 1, true, false));
  a = c.on_result(protocol::confirmed, 2);
  CHECK(is(entry(a, 5), 1, true, true));
}

// A Register that waits for E2 is stored by the hook, so the Resynced after the E2 Setup ends it and makes the RIC
// content known.
static void resynced_after_pending_register()
{
  core c;
  c.on_inventory(spec_of({5}), status_of({5, 9}), "1");
  c.on_started();
  c.on_hook_connected();
  CHECK(!c.on_result(protocol::pending, 0).write);
  actions a = c.on_resynced(1);
  CHECK(a.write && a.write->entries.size() == 1);
  CHECK(is(entry(a, 5), 1, false, false));
  // The request ended, so a late Result is ignored and the next change goes out at once.
  CHECK(!c.on_result(protocol::rejected, 1).write);
  c.on_setup_accepted(5, 1);
  CHECK(c.on_subscribed(5, 1).modify_definition == def({{5, {1}}}));
}

// A RIC Time To Wait answers pending; the hook retries and sends the final Result later, with E2 up all along.
static void register_pending_then_confirmed_while_e2_up()
{
  core c;
  c.on_inventory(spec_of({5}), status_of({5}), "1");
  c.on_started();
  c.on_setup_accepted(5, 1);
  CHECK(!c.on_subscribed(5, 1).modify_definition);
  CHECK(c.on_hook_connected().register_definition == def({{5, {1}}}));
  actions a = c.on_result(protocol::pending, 0);
  CHECK(!a.write && !a.modify_definition);
  // Still in flight: changes coalesce.
  CHECK(!c.on_subscribed(5, 2).modify_definition);
  a = c.on_result(protocol::confirmed, 1);
  CHECK(is(entry(a, 5), 1, true, true));
  CHECK(a.modify_definition == def({{5, {1, 2}}}));
}

static void withdraw_pending_then_confirmed_removes_entry()
{
  uint16_t rev;
  core     c = advertised({5}, rev);
  actions  a = c.on_inventory({}, {{5, 1, true, true}}, "7");
  CHECK(a.modify_definition == def({}));
  a = c.on_result(protocol::pending, rev);
  CHECK(!a.write);
  a = c.on_result(protocol::confirmed, rev + 1);
  CHECK(a.write && a.write->entries.empty());
}

// A restarted hook may give the new RAN Function the revision the old one had: that must not revive the old content.
static void revision_reset_on_reconnect()
{
  uint16_t rev;
  core     c = advertised({5}, rev);
  c.on_hook_disconnected();
  c.on_gone(5);
  CHECK(c.on_hook_connected().register_definition == def({}));
  actions a = c.on_resynced(rev);
  CHECK(!a.write || is(entry(a, 5), 1, false, false));
  c.on_setup_accepted(5, 1);
  CHECK(c.on_subscribed(5, 1).modify_definition == def({{5, {1}}}));
}

// Rule 2 while E2 is down: the RIC held the dApp at the last confirmation, so its entry waits for a revision without it.
static void withdraw_while_lost_waits_for_resync()
{
  uint16_t rev;
  core     c = advertised({5}, rev);
  c.on_lost();
  actions a = c.on_inventory({}, {{5, 1, true, false}}, "7");
  CHECK(a.modify_definition == def({}));
  CHECK(is(entry(a, 5), 1, false, false));
  a = c.on_result(protocol::pending, rev);
  CHECK(!a.write);
  a = c.on_resynced(rev + 1);
  CHECK(a.write && a.write->entries.empty());
}

// After an E2 Setup the hook reports the revision the RIC already holds. If that crosses a Modify on the socket, it is
// not the answer to the Modify.
static void repeated_confirmation_is_not_the_modify_result()
{
  for (bool resynced : {false, true}) {
    uint16_t rev;
    core     c = advertised({5}, rev);
    CHECK(c.on_inventory({}, {{5, 1, true, true}}, "7").modify_definition == def({}));
    actions a = c.on_result(protocol::confirmed, rev);
    CHECK(!a.write && !a.modify_definition);
    if (resynced) {
      a = c.on_resynced(rev);
      CHECK(!a.write && !a.modify_definition);
    }
    a = c.on_result(protocol::confirmed, rev + 1);
    CHECK(a.write && a.write->entries.empty());
  }
}

// The hook keeps a definition the RIC rejected and offers it again in the next E2 Setup, while a newer one is in flight.
static void late_confirmation_of_a_rejected_revision()
{
  uint16_t rev;
  core     c = advertised({5}, rev);
  CHECK(c.on_subscribed(5, 2).modify_definition);
  c.on_result(protocol::rejected, 0);
  CHECK(c.on_inventory({}, {{5, 1, true, true}}, "7").modify_definition == def({}));
  c.on_lost();
  actions a = c.on_result(protocol::confirmed, rev + 1);
  CHECK(!a.write || !a.write->entries.empty());
  a = c.on_resynced(rev + 1);
  CHECK(!a.write || !a.write->entries.empty());
  a = c.on_result(protocol::confirmed, rev + 2);
  CHECK(a.write && a.write->entries.empty());
}

// The RIC left the RAN Function out of the E2 Setup, so the hook added it again at the same revision: no Resynced.
static void confirmation_after_lost_restores_advertised()
{
  uint16_t rev;
  core     c = advertised({5}, rev);
  CHECK(is(entry(c.on_lost(), 5), 1, true, false));
  CHECK(is(entry(c.on_result(protocol::confirmed, rev), 5), 1, true, true));
}

// A revision ahead of the expected one can only belong to the last definition sent.
static void confirmation_ahead_of_the_count_is_taken()
{
  uint16_t rev;
  core     c = advertised({5}, rev);
  CHECK(c.on_gone(5).modify_definition == def({}));
  CHECK(is(entry(c.on_result(protocol::confirmed, rev + 2), 5), 1, false, false));
  CHECK(c.on_setup_accepted(5, 1).write);
  CHECK(c.on_subscribed(5, 1).modify_definition);
  CHECK(is(entry(c.on_result(protocol::confirmed, rev + 3), 5), 1, true, true));
}

// The hook counts revisions from 1 to 4095.
static void revision_wraps()
{
  core c;
  c.on_inventory(spec_of({5}), status_of({5}), "1");
  c.on_started();
  c.on_hook_connected();
  c.on_result(protocol::confirmed, 4095);
  c.on_setup_accepted(5, 1);
  CHECK(c.on_subscribed(5, 1).modify_definition);
  CHECK(!c.on_result(protocol::confirmed, 4095).write);
  CHECK(is(entry(c.on_result(protocol::confirmed, 1), 5), 1, true, true));
}

static void reset_on_start()
{
  core    c;
  actions a = c.on_inventory(spec_of({3, 5}), {{3, 1, true, true}, {5, 1, true, true}}, "4");
  CHECK(!a.write && !a.modify_definition);
  a = c.on_started();
  CHECK(a.write && a.write->entries.size() == 2);
  CHECK(is(entry(a, 3), 1, false, false));
  CHECK(is(entry(a, 5), 1, false, false));
  CHECK(a.write->based_on_resource_version == "4");
}

static void one_of_two_times_out()
{
  uint16_t rev;
  core     c = advertised({3, 5}, rev);
  actions  a = c.on_gone(3, true);
  CHECK(a.modify_definition == def({{5, {1}}}));
  CHECK(is(entry(a, 3), 1, false, true));
  a = c.on_result(protocol::confirmed, rev + 1);
  CHECK(is(entry(a, 3), 1, false, false));
  CHECK(entry(a, 5) == nullptr || is(entry(a, 5), 1, true, true));
}

static void resetup_keeps_advertisement()
{
  uint16_t rev;
  core     c = advertised({5}, rev);
  actions  a = c.on_setup_accepted(5, 1);
  CHECK(!a.modify_definition && !a.write);
  a = c.on_subscribed(5, 1);
  CHECK(!a.modify_definition && !a.write);
  // The new session starts a new function set: a different function replaces the old one.
  CHECK(c.on_setup_accepted(5, 1).release_dapps.empty());
  CHECK(c.on_subscribed(5, 2).modify_definition == def({{5, {2}}}));
}

static void token_rotation_withdraws()
{
  uint16_t rev;
  core     c = advertised({5}, rev);
  actions  a = c.on_inventory(spec_of({5}, 2), {{5, 1, true, true}}, "9");
  CHECK(a.release_dapps == ids{5});
  CHECK(a.modify_definition == def({}));
  CHECK(is(entry(a, 5), 2, false, false));
  int64_t generation = 0;
  CHECK(!c.validate_setup("hash5g1", generation));
  CHECK(c.validate_setup("hash5g2", generation) == 5u && generation == 2);
}

static void modify_coalesces()
{
  core c = started({3, 5, 7});
  for (uint32_t id : {3, 5, 7}) {
    c.on_setup_accepted(id, 1);
  }
  CHECK(c.on_subscribed(3, 1).modify_definition == def({{3, {1}}}));
  CHECK(!c.on_subscribed(5, 1).modify_definition);
  CHECK(!c.on_subscribed(7, 2).modify_definition);
  CHECK(c.on_result(protocol::confirmed, 2).modify_definition == def({{3, {1}}, {5, {1}}, {7, {2}}}));
  CHECK(!c.on_result(protocol::confirmed, 3).modify_definition);
}

static void validate_unknown_token()
{
  core    c;
  int64_t generation = 0;
  // Rule 1: no status entry yet, so no setup.
  c.on_inventory(spec_of({5}), {}, "1");
  c.on_started();
  CHECK(!c.validate_setup("hash5g1", generation));
  c.on_inventory(spec_of({5}), status_of({5}), "2");
  CHECK(!c.validate_setup("unknown", generation));
  CHECK(c.validate_setup("hash5g1", generation) == 5u && generation == 1);
}

static void writes_carry_resource_version()
{
  core c;
  c.on_inventory(spec_of({5}), {}, "41");
  actions a = c.on_started();
  CHECK(a.write && a.write->based_on_resource_version == "41");
  c.on_hook_connected();
  c.on_result(protocol::confirmed, 1);
  a = c.on_setup_accepted(5, 1);
  CHECK(a.write && a.write->based_on_resource_version == "41");
  c.on_subscribed(5, 1);
  a = c.on_result(protocol::confirmed, 2);
  CHECK(a.write && a.write->based_on_resource_version == "41");
  a = c.on_inventory(spec_of({5}), {}, "42");
  CHECK(a.write && a.write->based_on_resource_version == "42");
  a = c.on_lost();
  CHECK(a.write && a.write->based_on_resource_version == "42");
}

static void subscribed_after_gone_is_ignored()
{
  uint16_t rev;
  core     c = advertised({5}, rev);
  CHECK(c.on_gone(5).modify_definition == def({}));
  c.on_result(protocol::confirmed, rev + 1);
  for (actions a : {c.on_subscribed(5, 1), c.on_unsubscribed(5, 1), c.on_subscribed(7, 1)}) {
    CHECK(!a.modify_definition && !a.write && a.release_dapps.empty() && a.log.empty());
  }
  // A session under a superseded generation is gone too.
  c.on_setup_accepted(5, 1);
  c.on_inventory(spec_of({5}, 2), status_of({5}), "5");
  actions a = c.on_subscribed(5, 1);
  CHECK(!a.modify_definition && !a.write);
}

static void log_lines_have_no_tokens()
{
  uint16_t rev;
  core     c = advertised({5}, rev);
  actions  a = c.on_inventory({}, {{5, 1, true, true}}, "7");
  std::vector<std::string> lines = a.log;
  a = c.on_result(protocol::confirmed, rev + 1);
  lines.insert(lines.end(), a.log.begin(), a.log.end());
  lines.insert(lines.end(), a.write->log.begin(), a.write->log.end());
  CHECK(!lines.empty());
  for (const auto& line : lines) {
    CHECK(line.rfind("event=", 0) == 0 && line.find("dapp=") != std::string::npos);
    CHECK(line.find("hash") == std::string::npos);
  }
}

// Runs all tests, or the one named in the first argument.
int main(int argc, char** argv)
{
#define RUN(test)                                                                                                      \
  if (argc < 2 || std::string(argv[1]) == #test) {                                                                     \
    std::fprintf(stderr, "== %s\n", #test);                                                                            \
    test();                                                                                                            \
  }
  RUN(advertise_after_setup_and_subscription);
  RUN(no_advertise_without_subscription);
  RUN(rejected_modify_keeps_advertised_false);
  RUN(lost_clears_advertised);
  RUN(withdraw_on_spec_removal);
  RUN(withdraw_cancels_add_in_flight);
  RUN(orphan_status_entry_removed);
  RUN(orphan_kept_until_register_confirmed);
  RUN(register_result_is_not_modify_confirmation);
  RUN(disconnect_with_modify_in_flight_recovers);
  RUN(withdraw_while_lost_waits_for_resync);
  RUN(resynced_after_pending_register);
  RUN(register_pending_then_confirmed_while_e2_up);
  RUN(withdraw_pending_then_confirmed_removes_entry);
  RUN(revision_reset_on_reconnect);
  RUN(repeated_confirmation_is_not_the_modify_result);
  RUN(late_confirmation_of_a_rejected_revision);
  RUN(confirmation_after_lost_restores_advertised);
  RUN(confirmation_ahead_of_the_count_is_taken);
  RUN(revision_wraps);
  RUN(reset_on_start);
  RUN(one_of_two_times_out);
  RUN(resetup_keeps_advertisement);
  RUN(token_rotation_withdraws);
  RUN(modify_coalesces);
  RUN(validate_unknown_token);
  RUN(writes_carry_resource_version);
  RUN(subscribed_after_gone_is_ignored);
  RUN(log_lines_have_no_tokens);
  std::fprintf(stderr, "all core tests passed\n");
}
