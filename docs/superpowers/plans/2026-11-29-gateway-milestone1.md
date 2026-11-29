# Gateway RAN Function, Milestone 1 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** When ORCA starts the Gateway pod next to the sandbox DU, the DU announces the E2SM-DAPP RAN Function (ID 255) to the Near-RT RIC with a RIC Service Update, and withdraws it when the Gateway goes away, without restarting the DU.

**Architecture:** OCUDU (DU) gains a RIC Service Update procedure, a registry of external RAN Functions included in E2 Setup, and a Unix socket server through which a local client registers opaque RAN Function Definitions. A minimal C++ Gateway (`orca/gateway/`) encodes an E2SM-DAPP RAN Function Definition (empty dApp list) and registers it over the socket. ORCA mounts the socket directory into the Gateway Deployment; the sandbox mounts it into the DU and gains an `orca` bootstrap step.

**Tech Stack:** C++17 (OCUDU code base, its async_task/coroutine procedures, its generated E2AP ASN.1, gtest); C++ + asn1c (mouse07410 fork, APER) for the Gateway; Go (ORCA controller, envtest); Kind, Flux, Helm, bash.

**Spec:** `docs/superpowers/specs/2026-11-29-gateway-ran-function-design.md` (v2 + spike result). Milestone 1 only; Milestones 2 and 3 get their own plans.

## Global Constraints

- Deadline: Milestone 1 working on the sandbox by 2026-12-06.
- E2SM-DAPP: RAN Function ID `255`, OID `1.3.6.1.4.1.53148.1.1.255.3`, short name `E2SM-DAPP`, description `DAPP Service Model for E2/E3 bridge` (from `dApp-flexric/src/sm/dapp_sm/dapp_sm_id.h`). ASN.1: `dApp-framework/dApp-flexric/src/sm/dapp_sm/ie/asn/e2sm_dapp_v0_standard.asn`.
- External function revision starts at 1, monotonic, mod 4096; the hook owns ID and revision.
- Socket: `/var/run/orca/e2/du.sock` (hostPath dir `/var/run/orca/e2`, mode 0750). Peer must match the configured UID (default 65532, the Gateway's `runAsUser`). OID allow-list: only the E2SM-DAPP OID.
- Gateway gone = explicit Deleted after a 3 s grace without reconnection (the RIC notices a dropped connection only after 20 s to 2 min, spike 2026-11-29).
- E2 Setup must include every registered external function.
- OCUDU work on branch `feat/e2-external-ran-functions` from `de11750b` in `~/projects/ocudu`. The sandbox DU image tag becomes `ocudu-sandbox/du:e2ext-<shortsha>`; the CU image is unchanged (same base commit).
- KPM and RC on the DU must keep working: sandbox `./validate.sh` all PASS after the change.
- ORCA and Gateway work on branch `feat/gateway` in `~/projects/orca-worktrees/gateway`. ORCA must keep `make test` green and golangci-lint v2.1.0 at 0 issues.
- Comment style in OCUDU: `docs/agents/code_comments.md`; time config as `std::chrono` types (`AGENTS.md`).
- American English, no em dashes anywhere (code, comments, commits, docs).
- Verification of the RIC side: `kubectl --context kind-ocudu-sandbox -n ricplt exec deploy/deployment-ricplt-e2mgr -- curl -s localhost:3800/v1/nodeb/gnbd_001_001_00019b_0` (`gnb.ranFunctions`). Always pass `--context`; never change the default context.

## Socket protocol v1 (contract between Tasks 2 and 3)

Every frame: `u32 length` (big endian, bytes after this field) | `u8 version` (=1) | `u8 type` | payload. Strings and blobs are length-prefixed (`u16` for strings, `u32` for blobs), big endian.

| type | name | direction | payload |
|---|---|---|---|
| 1 | Hello | hook to client | `str globalE2NodeId`, `u8 e2Up` (0/1) |
| 2 | Register | client to hook | `str oid`, `blob definition` |
| 3 | Modify | client to hook | `u16 ranFunctionId`, `blob definition` |
| 4 | Deregister | client to hook | `u16 ranFunctionId` |
| 5 | Result | hook to client | `u16 ranFunctionId`, `u8 outcome` (0 confirmed, 1 rejected, 2 pending), `u16 revision`, `u8 reason` (pending: 0 e2_down, 1 time_to_wait; rejected: 0 not_allowed, 1 ric_rejected, 2 ric_failure, 3 bad_request) |
| 6 | Resynced | hook to client | `u16 ranFunctionId`, `u16 revision` |
| 7 | Lost | hook to client | (empty) |

Rules: the hook sends Hello right after accept. Register of an allowed OID returns Result(confirmed) once the RIC acknowledges it, or pending(e2_down) if E2 is not up (the function is then included in the next E2 Setup, followed by Resynced). A connection may own one function. Closing the connection starts the 3 s grace; reconnecting and sending Register with the same OID within the grace keeps the function (no RIC event, Result(confirmed) with the current revision).

## Review Focus

1. DU restart with a Gateway registered: the next E2 Setup must carry ID 255 and the client must get Resynced (spike: E2 Setup replaces the RIC's list). Test: `e2_setup_includes_external_functions` (Task 1) and live step in Task 6.
2. Gateway killed (SIGKILL, no Deregister): after the 3 s grace the RIC must lose ID 255. Test: `grace_expiry_deregisters` (Task 2) and live step in Task 6.
3. RIC answers Failure or never answers: the client must get pending/rejected, never confirmed, and the registry must not claim the function is on the RIC. Test: `service_update_failure_keeps_previous_state`, `service_update_timeout` (Task 1).
4. Two concurrent changes (Register then immediate Deregister): one Service Update at a time, final RIC state matches the last request. Test: `updates_are_serialized` (Task 1).
5. A non-Gateway process connecting to the socket (wrong UID) or registering another OID: refused, nothing sent to the RIC. Test: `rejects_wrong_peer_uid`, `rejects_unlisted_oid` (Task 2).

---

### Task 1: RIC Service Update procedure and external RAN Function registry (OCUDU)

**Files:**
- Create: `lib/e2/common/e2_external_ran_functions.h`, `lib/e2/common/e2_external_ran_functions.cpp`
- Create: `lib/e2/procedures/e2ap_ric_service_update_procedure.h`, `lib/e2/procedures/e2ap_ric_service_update_procedure.cpp`
- Modify: `lib/e2/common/e2_impl.h`, `lib/e2/common/e2_impl.cpp` (outcome dispatch for `ric_service_upd_ack` / `ric_service_upd_fail`, new entry point), `include/ocudu/e2/e2_event_manager.h` (new outcome event), `lib/e2/common/e2ap_asn1_helpers.h` (E2 Setup includes external functions), `lib/e2/procedures/e2_setup_routine.cpp` (do not pass external OIDs to `e2sm_mngr.add_supported_ran_function`; mark them confirmed and notify), `include/ocudu/e2/e2.h` (interface), CMake lists.
- Test: `tests/unittests/e2/e2_ric_service_update_procedure_test.cpp` (pattern: `e2_conn_upd_procedure_test.cpp`, `dummy_ric.h`)

**Interfaces:**
- Produces:
  - `enum class e2_ext_outcome { confirmed, rejected, pending };` `enum class e2_ext_reason : uint8_t` matching the protocol table.
  - `struct e2_ext_result { uint16_t ran_function_id; e2_ext_outcome outcome; uint16_t revision; e2_ext_reason reason; };`
  - `class e2_external_ran_functions` (owned by the E2 agent, accessed only on the E2 control executor): `bool is_allowed(std::string_view oid) const;` `uint16_t add(std::string oid, byte_buffer def)` (returns ID 255 for the E2SM-DAPP OID; revision starts at 1), `void modify(uint16_t id, byte_buffer def)` (revision +1 mod 4096), `void remove(uint16_t id)`, `std::vector<entry> list() const` with `struct entry { uint16_t id; std::string oid; uint16_t revision; byte_buffer definition; bool on_ric; };`, `void set_on_ric(uint16_t id, bool)`; constructor takes the allow-list `std::vector<std::string>`.
  - `async_task<e2_ext_result> e2_interface::handle_external_function_change(uint16_t id, e2_ext_change change)` with `enum class e2_ext_change { added, modified, deleted }`: builds `RICserviceUpdate` (transaction ID from a per-agent counter, RAN Functions Added / Modified / Deleted list with ID, revision, OID and definition), waits for the outcome event with timeout `std::chrono::seconds{5}`, maps ACK with the ID in Accepted to confirmed, ID in Rejected to rejected(ric_rejected), Failure to rejected(ric_failure) unless Time To Wait is present (then pending(time_to_wait)), timeout or E2 not connected to pending(e2_down). On anything but confirmed, the registry's `on_ric` stays as before (E2AP §8.3.4.3).
  - Changes are serialized through the existing `fifo_async_task_scheduler` of `e2_impl`.
  - E2 Setup: `fill_asn1_e2ap_setup_request` appends every registry entry to RAN Functions Added; on Setup Response, entries in Accepted get `on_ric = true` and a callback `std::function<void(uint16_t id, uint16_t revision)> on_resynced` (set by Task 2) is called.
- [ ] **Step 1: Write the failing tests** (gtest, using the existing dummy RIC/notifier helpers):
  - `registry_assigns_255_and_revision_1`: `add("1.3.6.1.4.1.53148.1.1.255.3", def)` returns 255; `list()[0].revision == 1`; `modify` makes it 2; from 4095 the next `modify` wraps to 1 (0 is skipped: e2mgr omits revision 0, which would look like "no revision"); `is_allowed("1.3.6.1.4.1.53148.1.2.2.2") == false`.
  - `service_update_added_confirmed`: the procedure emits a `RICserviceUpdate` whose Added list has ID 255, revision 1, the OID and the definition bytes; injecting an ACK with 255 in Accepted yields `{255, confirmed, 1}` and `on_ric == true`.
  - `service_update_failure_keeps_previous_state`: inject `RICserviceUpdateFailure` without TTW: result rejected(ric_failure), `on_ric` unchanged.
  - `service_update_failure_with_ttw_is_pending`: Failure with TTW: pending(time_to_wait).
  - `service_update_timeout`: no answer within 5 s (advance the test timers): pending(e2_down).
  - `updates_are_serialized`: schedule added then deleted back to back: exactly one message in flight; after ACKing the first, the second is sent with Deleted.
  - `e2_setup_includes_external_functions`: with a registry entry present, the E2 Setup Request built by `fill_asn1_e2ap_setup_request` contains ID 255 in RAN Functions Added next to KPM/RC, and a Setup Response accepting it sets `on_ric` and calls `on_resynced(255, revision)`; `e2sm_mngr` does not log an error for the external OID.
- [ ] **Step 2: Build and run, expect FAIL**: `cmake --build build --target e2_ric_service_update_procedure_test -j4 && ./build/tests/unittests/e2/e2_ric_service_update_procedure_test`. (Ask Helena before the first build in `~/projects/ocudu/build`; if she declines, configure a separate `build-e2ext` dir with the same flags as `ocudu-sandbox/bootstrap.sh` step `odu`.)
- [ ] **Step 3: Implement** the Interfaces above. Follow `e2ap_connection_update_procedure` and `e2ap_setup_procedure` for structure, the event manager for outcome delivery.
- [ ] **Step 4: Run** the new test plus `e2_setup_procedure_test`, `e2_setup_routine_test`, `e2_subscription_setup_test`, `ric_connection_setup_routine_test`: all PASS.
- [ ] **Step 5: Commit**: `git commit -m "e2: RIC Service Update procedure and external RAN Function registry"`

### Task 2: External RAN Function socket server in the DU (OCUDU)

**Files:**
- Create: `lib/e2/gateways/e2_external_function_server.h`, `lib/e2/gateways/e2_external_function_server.cpp`, `lib/e2/gateways/e2_ext_protocol.h` (frame codec, protocol v1 above)
- Modify: `apps/helpers/e2/e2_appconfig.h` (new `e2_external_functions_appconfig { bool enabled = false; std::string socket_path = "/var/run/orca/e2/du.sock"; uint32_t allowed_uid = 65532; std::chrono::milliseconds grace{3000}; }`), its CLI11/YAML schema next to the other e2 options (keys under `e2: external_functions: {enabled, socket_path, allowed_uid, grace_ms}`), the DU E2 agent factory (`lib/e2/common/e2_du_factory.cpp` and the app unit that builds it) to start the server when enabled.
- Test: `tests/unittests/e2/e2_external_function_server_test.cpp`

**Interfaces:**
- Consumes: Task 1 registry and `handle_external_function_change`, `on_resynced`.
- Produces: `class e2_external_function_server { start(); stop(); }`. One listening `AF_UNIX`/`SOCK_STREAM` socket; creates the parent dir if missing with mode 0750; unlinks a stale socket file; checks `SO_PEERCRED.uid == allowed_uid` on accept (else close). Uses OCUDU's io_broker for readiness and posts all registry/procedure work to the E2 control executor. Sends Hello (global E2 Node ID as rendered by the E2 agent, e.g. `gnbd_001_001_00019b_0` form, plus E2 state) on accept; Lost to all clients when E2 drops; Resynced after an E2 Setup that accepted the client's function.
- [ ] **Step 1: Write the failing tests** (use a socketpair or a temp socket path and a fake E2 interface that records calls and answers results):
  - `frame_codec_roundtrip`: encode/decode every message type of the table; truncated frame and wrong version are rejected.
  - `register_confirmed_flow`: client sends Register(E2SM-DAPP OID, def); fake E2 answers confirmed; client receives Result(255, confirmed, 1).
  - `rejects_unlisted_oid`: Register("1.3.6.1.4.1.53148.1.2.2.2") gives Result(rejected, not_allowed) and no E2 call.
  - `rejects_wrong_peer_uid`: with `allowed_uid` set to a UID different from the test process, the connection is closed without Hello.
  - `grace_expiry_deregisters`: client registers then closes; before 3 s no Deleted; after 3 s exactly one `deleted` change.
  - `reconnect_within_grace_keeps_function`: close, reconnect and Register same OID within the grace: no E2 call, Result(confirmed, current revision).
  - `deregister_is_immediate`: Deregister triggers `deleted` without waiting for the grace.
- [ ] **Step 2: Run, expect FAIL**: `cmake --build build --target e2_external_function_server_test -j4 && ./build/tests/unittests/e2/e2_external_function_server_test`
- [ ] **Step 3: Implement** server, codec and config wiring. With `enabled: false` (default) nothing changes for existing deployments.
- [ ] **Step 4: Run** the new test, the Task 1 test and the existing E2 tests: PASS. Build `odu` (`cmake --build build --target odu -j10`).
- [ ] **Step 5: Commit**: `git commit -m "e2: external RAN Function socket server for the DU"`

### Task 3: Minimal Gateway (orca/gateway)

**Files:**
- Create: `gateway/CMakeLists.txt`, `gateway/src/main.cpp`, `gateway/src/e2_client.{h,cpp}` (socket client, protocol v1), `gateway/src/e2sm_dapp_definition.{h,cpp}` (encoder), `gateway/src/protocol.h` (same frame layout as Task 2, written from the table, not copied from OCUDU), `gateway/Dockerfile`, `gateway/test/gateway_test.cpp`, `gateway/README.md`
- Modify: `Makefile` (targets `gateway-build`, `gateway-test`, `gateway-docker-build IMG_GATEWAY=...`), `.github/workflows/` only if a gateway job is cheap (optional, decide in the task and say so).

**Interfaces:**
- Produces: image `orca-gateway:<tag>` whose entrypoint `/gateway` runs as UID/GID 65532; flags/env: `GATEWAY_E2_SOCKET` (default `/var/run/orca/e2/du.sock`), `NODE_NAME` (Downward API, logged only in M1); `/gateway --check-ready` exits 0 iff the running instance has a confirmed or pending registration (state shared via a file `/tmp/gateway.state` written by the main process).
- Encoder: `std::vector<uint8_t> encode_e2sm_dapp_ran_function_definition()` returns APER of `E2SM-DAPP-RANFunctionDefinition` with `ranFunction-Name` (short name `E2SM-DAPP`, OID, description, no instance) and no optional parts (empty dApp list in Milestone 1). asn1c (mouse07410 fork, pinned commit, `-fcompound-names -no-gen-example -findirect-choice -fno-include-deps`, APER only) runs in the Docker build stage and in `make gateway-build` if installed; generated code is not committed.
- Behavior: connect with backoff (1 s up to 10 s); read Hello; send Register; log every Result/Resynced/Lost; on SIGTERM send Deregister, wait up to 2 s for Result, exit 0; on socket loss reconnect and re-register.
- [ ] **Step 1: Write the failing tests** (`gateway/test`, plain asserts or gtest if available in the build image):
  - `definition_decodes`: decoding the encoder output with the same asn1c code yields short name `E2SM-DAPP`, the OID and the description; the bytes are stable across two calls.
  - `client_registers_and_handles_result`: against an in-test fake hook on a temp socket: Hello, Register received with the OID and the definition, Result(confirmed) makes the state file say `confirmed`.
  - `sigterm_sends_deregister`.
- [ ] **Step 2: Run, expect FAIL**: `make gateway-test`
- [ ] **Step 3: Implement**; multi-stage Dockerfile (build stage with asn1c and cmake; runtime `gcr.io/distroless/cc:nonroot`).
- [ ] **Step 4: Run** `make gateway-test` PASS; `make gateway-docker-build IMG_GATEWAY=orca-gateway:m1` succeeds.
- [ ] **Step 5: Commit**: `git commit -m "gateway: minimal Gateway registering the E2SM-DAPP RAN Function"`

### Task 4: ORCA mounts the E2 socket into the Gateway

**Files:**
- Modify: `internal/controller/gateway.go` (pod spec), `internal/controller/gateway_test.go`, `cmd/main.go` (flags `--gateway-e2-socket-dir`, default `/var/run/orca/e2`, and `--gateway-readiness-probe`, default `true`), `charts/orca/templates/deployment.yaml` and `values.yaml` (`gateway.e2SocketDir`, `gateway.readinessProbe`), `testbed/04-install-orca.sh` (pass `gateway.readinessProbe=false` when `ORCA_GATEWAY_IMAGE` is the pause image), `docs/design/dapp-lifecycle.md` (one paragraph: Gateway mounts and readiness).

**Interfaces:**
- Gateway Deployment pod: volume `e2-socket` hostPath `<dir>` type `DirectoryOrCreate`, mounted at the same path; container env `GATEWAY_E2_SOCKET=<dir>/du.sock`; `securityContext.runAsUser/runAsGroup = 65532`, `runAsNonRoot: true`; readiness probe `exec: ["/gateway","--check-ready"]`, period 2 s, only when `--gateway-readiness-probe` is true (the e2e console cluster keeps the pause image and no probe). Fields set only by ORCA, so an unchanged Deployment is not updated (existing CreateOrUpdate pattern).
- [ ] **Step 1: Failing test** in `gateway_test.go`: `ensureGateway` produces the volume, mount, env, securityContext and probe above; a second call does not change the Deployment's generation.
- [ ] **Step 2: Run**: `make test` (expect the new test to FAIL).
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** `make test` PASS and golangci-lint v2.1.0 0 issues (`GOTOOLCHAIN=go1.24.0 <release binary> run ./...`). Re-run `hack/console/cluster-up.sh` and `go run ./hack/console -run-scenarios` on `orca-e2e` (pause image, probe off): 0 FAIL, s8 BLOCKED.
- [ ] **Step 5: Commit**: `git commit -m "gateway: mount the E2 socket dir and probe readiness"`

### Task 5: Sandbox wiring (ocudu-sandbox)

**Files:**
- Modify: `~/projects/ocudu-sandbox/ran/30-du.yaml` (hostPath volume `/var/run/orca/e2`, mount, `e2.external_functions.enabled: true` in du.yml), `bootstrap.sh` (DU image from the feature branch build with tag `ocudu-sandbox/du:e2ext-<shortsha>`; new step `orca`: `CLUSTER_NAME=ocudu-sandbox FLUX_COMPONENTS=source-controller,helm-controller ~/projects/orca/testbed/03-install-fluxcd.sh`, Gateway image build + `kind load`, `CLUSTER_NAME=ocudu-sandbox ORCA_SOURCE=local ORCA_GATEWAY_IMAGE=orca-gateway:m1 testbed/04-install-orca.sh` from the `feat/gateway` worktree), `README.md`, `NOTES.md`.
- [ ] **Step 1:** Rebuild DU image, `./up.sh`, `./validate.sh`: all 14 PASS; e2mgr shows the DU CONNECTED with KPM (2) and RC (3) and no 255.
- [ ] **Step 2:** Run the `orca` step; ORCA Ready in `orca-system`. (The sandbox already has Flux and the old CRDs from 2026-11-24; the step must be idempotent over that.)
- [ ] **Step 3:** Commit in ocudu-sandbox: `git commit -m "Sandbox: DU with external RAN Functions, orca bootstrap step"`

### Task 6: Live verification of Milestone 1

- [ ] **Step 1:** Apply a DappManifest pinned to `ocudu-sandbox-worker2` (the DU node) using the sample chart. Expected within 10 s of the Gateway pod Running: e2mgr lists `ranFunctionId 255` with the E2SM-DAPP OID and revision 1 for `gnbd_001_001_00019b_0`; Gateway Ready; DappManifest `GatewayReady=True` (Registered/Advertised stay Pending in Milestone 1, by design); DU restart count unchanged.
- [ ] **Step 2:** Decode the stored definition hex with the E2SM-DAPP ASN.1 (pycrate or asn1c) and check name and OID.
- [ ] **Step 3:** `kubectl delete pod` the Gateway (Deployment recreates it): ID 255 stays on the RIC, no Service Update sent (DU log).
- [ ] **Step 4:** `./up.sh` (DU restart) with the Gateway running: after E2 Setup the RIC lists 255 again; Gateway logs Resynced.
- [ ] **Step 5:** Delete the DappManifest: the Gateway goes away, and within 3 s plus the RIC's 10 ms ack, ID 255 is gone from e2mgr; KPM and RC still listed; `./validate.sh` all PASS.
- [ ] **Step 6:** Record results in `ocudu-sandbox/NOTES.md` and `orca/LOG.md`; report to Helena. Pushes, PRs (orca) and the OCUDU branch publication only after her OK.
