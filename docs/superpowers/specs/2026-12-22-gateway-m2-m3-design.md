# Gateway RAN Function, Milestones 2 and 3: design

Status: draft for Helena's approval (brainstorm and spike of 2026-12-22). Refines Milestones 2 and 3 of
`2026-11-29-gateway-ran-function-design.md` (the parent spec); where the two differ, this document wins. Milestone 1 is
done (PR #12) and verified live on the OCUDU sandbox, including Resynced.

## Intent

The dissertation's core contribution is the consistency of the dApp inventory between the SMO and the Near-RT RIC: the
dApps the RIC sees (A) are exactly the dApps ORCA intends (I) that are registered and alive over E3 (R), A = I ∩ R,
with any divergence bounded in time. Milestone 1 made the Gateway visible to the RIC with an empty dApp list. These two
milestones make the list real, authenticated and live, and make the Gateway a RAN Function in substance by feeding
dApps real DU data over E3. Helena wants the defense to show something real; this is that demonstration, and it is
also the system the consistency evaluation (fault injection) will run on.

## Goals

1. **Authenticated registration.** A dApp completes E3 Setup only with the token ORCA issued for it, and receives the
   dApp ID ORCA reserved. Wrong or missing token: rejected, never listed.
2. **Real dApp list.** A dApp enters the `DAppE3Subscription-List` of the E2SM-DAPP RAN Function Definition after E3
   Setup and its first E3 subscription, and leaves it when it is removed from the intent, releases, or dies. Each
   change reaches the RIC as a RIC Service Update with RAN Function 255 in Modified.
3. **Liveness.** A dApp that crashes or hangs is detected by a missing E3 heartbeat and withdrawn within a bounded,
   configurable time.
4. **Status written by the Gateway** under the 5-rule contract of `docs/design/dapp-lifecycle.md`, so a DappManifest
   reaches `Ready=True` (Registered and Advertised) and deletion completes through the Gateway, not by timeout.
5. **Real DU data over E3.** A test dApp subscribes to a "DU metrics" E3 service and receives OCUDU scheduler metrics
   from the sandbox DU.
6. **Measurable.** Every state change (setup accepted or rejected, subscribed, advertised, withdrawn, heartbeat
   timeout, status written) is logged with a timestamp and the dApp ID, so the evaluation can compute divergence windows
   and convergence times from logs.

## Non-goals

- dApp control actions into the DU (E3 control). Telemetry only.
- The CU. Only the DU hosts the Gateway.
- Path B on the xApp side (xApp reading the dApp list from the RIC). The list is published; consuming it is later work.
- Python dApps. The libe3 SWIG bindings lack subscription and indication callbacks; the test dApp is C++.
- E3 subscription expiry and refresh (nGRG §4.4.1, §4.4.2).
- Sub-10 ms behavior. Metrics arrive at OCUDU's metrics period (about 1 s in the sandbox); latency is out of scope.

## Anti-goals

- **The DU hook learns about dApps.** It must stay a generic data and RAN Function channel. If any DU change needs a
  dApp ID, a token or an E3 concept, the design is wrong.
- **KPM or RC change.** No diff under `lib/e2/e2sm/e2sm_kpm` or `lib/e2/e2sm/e2sm_rc`, and the sandbox `validate.sh`
  KPM checks keep passing. This is the agnosticism premise of Ch.4 (existing RAN Functions unaware of dApps, the
  Gateway the only dApp-aware component in the node).
- **Advertising a dApp that is not both intended and alive**, beyond the bounded windows below.

## Constraints

- Defense in February 2027; this work must leave room for the evaluation and the text. Estimate: 7.5 to 9 working days
  (spike notes, `.superpowers/spike-e3.md`).
- Gateway and test dApp share one libe3 fork. E3-SetupRequest and E3-PDU have no extension markers, so the fork is not
  wire compatible with unpatched libe3 peers. Ch.5 must say so.
- Existing contracts stay: socket protocol v1 frames of Milestone 1 (new frame types are added, none change), the
  DappInventory spec written by ORCA, the Gateway RBAC (get/list/watch DappInventory, get/patch its status).
- American English, no em dashes, OCUDU comment style and `std::chrono` for time config.

## Approaches considered

- **A (chosen): M2 plus M3 with real DU metrics.** Real authenticated list, heartbeat liveness, DU metrics exported by
  the hook and served by the Gateway over E3. About 1.5 to 2 working days more than B, and it answers the reviewer's
  question about where the Gateway's E3 data comes from.
- **B: M2 with a synthetic E3 service in the Gateway.** Same consistency mechanism, no DU change. Rejected: shows no real
  RAN data, which Helena considers essential for the defense.
- **C: token in an existing E3 Setup field, no ASN.1 fork, synthetic service.** Rejected: weaker authentication story
  (nGRG §3.4 asks for authentication without defining it; extending E3AP is the stronger argument) and saves only about
  a day.

Liveness, considered separately:

- **E3 heartbeat in the libe3 fork (chosen).** Independent of Kubernetes, catches a hung process whose pod is Ready, and
  the timeout is the bounded window the evaluation measures.
- Kubernetes pod readiness as the signal. Rejected: "alive" would depend on the kubelet instead of E3, and a hung
  dApp with a Ready pod stays advertised.
- Explicit release only. Rejected: a crash would break A ⊆ I ∩ R with no bound.

## Design

### 1. libe3 fork

Upstream wineslab/dApp-framework `dApp-libe3` at a pinned commit plus one patch kept in this repo (builder's choice of
path, e.g. `gateway/third_party/libe3/`), applied at Docker build time by both the Gateway and the test dApp images.
(My call: no separate fork repository, so the change stays reviewable in one diff.) The spike patch
(`.superpowers/spike-e3-libe3-patch.py`) is the starting point.

- `E3-SetupRequest` gains `authToken OCTET STRING (SIZE (1..256)) OPTIONAL`; `E3Config::auth_token` (dApp role) sends
  it.
- RAN role: `E3Config::setup_validator(const SetupRequest&) -> optional<dApp ID>` decides the ID or rejects. The
  agent no longer picks IDs itself when a validator is set. A setup for an ID that is still registered (a restarted
  dApp before its heartbeat timed out) replaces the stale registration and its subscriptions.
- Negative SetupResponse omits `dAppIdentifier` (upstream bug: it sent 0, outside `E3-DAppID (1..100)`, so the
  response failed to encode and the dApp only saw a timeout). Report upstream.
- Heartbeat: a new `E3-PDU` choice (dApp to RAN, carries the dApp ID). The dApp role sends it every
  `heartbeat_period` (default 1 s) after a positive setup. The RAN role unregisters a dApp with no heartbeat for
  `heartbeat_timeout` (default 3 s), exactly as if it had sent a ReleaseMessage.
- RAN-side event callback with the dApp ID and the event (registered, subscribed, unsubscribed, released, timed out),
  replacing the argument-less status handler for the Gateway's needs.
- Unit tests for each addition in libe3's own test suite.

### 2. DU hook: metrics stream (OCUDU, branch `feat/e2-external-ran-functions`)

- Socket protocol v1 gains `Subscribe{stream}` (client to hook) and `Data{seq, payload}` (hook to client), as the
  parent spec foresaw. One stream for now: DU cell metrics.
- Source: the scheduler cell metrics OCUDU already produces each metrics period. The tap point must not modify E2SM-KPM
  or E2SM-RC code; a second sink next to the KPM provider on the DU metrics path is acceptable if KPM's behavior and
  code are unchanged. Exact tap point left to the builder, checked by the anti-goal above.
- Payload: a fixed, versioned binary layout with a small subset (per cell: PCI, PRBs, DL and UL grant counts; per UE:
  CQI, DL and UL bitrate). Exact fields and layout left to the builder; the layout version is the first field.
- The hook sends Data only to clients that subscribed, at the metrics period. No dApp concepts anywhere.

### 3. Gateway

- **E3 agent** (libe3, RAN role, ZMQ IPC under `/var/run/orca/e3-ipc/`). The setup validator looks the received token
  up by SHA-256 against `tokenHash` in `DappInventory/<node>.spec`. On a match it first ensures the dApp's status entry
  exists (rule 1, `registered: false`, conditional write), then returns the reserved ID. Unknown token: reject. The
  token and `dAppName` are not logged at INFO. If the status write fails, the setup is rejected and the dApp retries
  (my call: never accept a setup that rule 1 has not covered).
- **Token rotation** (a new spec entry generation for the same ID): the session authenticated under the old
  generation no longer counts; the dApp is withdrawn and must set up again with the new token, and the status entry
  reports the new generation. (My call, from the DappInventory field comment "the Gateway reports Registered and
  Advertised for this generation"; it costs a short advertised gap at each rotation.)
- **E3 service "DU metrics"**: one E3 RAN function in libe3's SM registry, fed by the hook's Data frames; each Data
  payload becomes an indication to every dApp subscribed to it.
- **Inventory loop**: list and watch `DappInventory/<node>` through the API server with the pod's ServiceAccount
  token; every status write is a patch carrying the `resourceVersion` it was based on (rule 4). Rules 2, 3 and 5 as in
  `dapp-lifecycle.md`. Writes `status.e2NodeId` from the hook's Hello.
- **Advertising**: the advertised set is the dApps that are in the spec, registered, alive and subscribed to at least
  one E3 service. On every change of that set the Gateway re-encodes the RAN Function Definition with one Report style
  item carrying `dappE3Subscriptions` (dApp ID and its subscribed E3 RAN function IDs, as the reference encoder does in
  `dApp-flexric/src/sm/dapp_sm/enc/dapp_enc_asn.c`) and sends Modify to the hook. `advertised: true` only on a confirmed
  revision that contains the dApp; a withdrawal keeps the status entry until a confirmed revision without it (rule 2).
  On `Lost`, nothing counts as advertised; on `Resynced`, the confirmed revision is the one the RIC holds.
- **Readiness** as in Milestone 1 plus rule 5 (reset on start before ready).

### 4. ORCA

- DappInventory status gains `e2NodeId`.
- The Gateway Deployment mounts the hostPath `/var/run/orca/e3-ipc` (DirectoryOrCreate) at the same path.
- The dApp chart contract gains the same hostPath mount, next to the token Secret mounted at
  `/var/run/orca/e3/token`. The test dApp runs as UID 65532 like the Gateway, so both can use the IPC sockets.
  (My call: same UID is the simplest working permission model; a shared group is the general answer for other dApps,
  documented in the chart contract.)

### 5. Test dApp and sandbox

- A C++ dApp on the libe3 fork (image built in this repo): reads the token file, sets up, heartbeats, subscribes to DU
  metrics, logs each indication with its age. A minimal Helm chart for it following the dApp chart contract.
- Sandbox: DU image rebuilt from the OCUDU branch; the e2e console scenarios run against the real Gateway (auto mode
  off).

## Bounded windows (what the evaluation will measure)

- Crash or hang of a dApp: withdrawn after at most `heartbeat_timeout` plus one RIC Service Update round trip.
- Gateway restart: everything withdrawn after the DU grace (3 s) unless the Gateway reconnects within it; status reset
  before readiness (rule 5).
- dApp removed from the intent: withdrawn before ORCA deletes its pod (delete flow, already enforced by ORCA).
- E2 drop: `Lost` means nothing counts as advertised until `Resynced` or a new confirmation.

## Verification

- The stored RAN Function Definition in e2mgr, decoded with the E2SM-DAPP ASN.1, lists exactly the dApps that are
  `advertised` in `DappInventory/<node>.status`, after create, scale to two dApps, delete, and each fault below.
- Wrong or missing token: setup rejected (negative response), never listed, no status `registered: true`.
- `kill -9` of the test dApp: withdrawn within `heartbeat_timeout` plus one Service Update; the restarted dApp is
  listed again under the same ID.
- The test dApp receives DU metrics whose values track the sandbox (UE attached: non-zero DL grants and bitrate).
- Anti-goals: no diff in `e2sm_kpm` or `e2sm_rc`; `validate.sh` 14 PASS; the hook code has no dApp, token or E3 terms.
- ORCA `make test` green, golangci-lint at 0 issues; Gateway and libe3 tests in `make gateway-test`.

## Risks

- The inventory loop (watch, conditional patches, 5 rules) is the largest and most correctness-sensitive piece.
- libe3 is pre-1.0 (0.0.5); its ZMQ IPC multi-dApp behavior beyond the examples is untested by us.
- The metrics tap point might be harder to keep apart from KPM than the desk check suggests.
- Time: holidays fall inside the estimate.

## Left to the builder

- Patch location and how the Docker builds apply it; libe3 heartbeat PDU name and tag.
- DU metrics layout and fields, the Subscribe/Data frame layout, the tap point (within the anti-goals).
- Gateway internals: HTTP and JSON libraries for the API server (libcurl and nlohmann-json are the defaults, libe3
  already needs nlohmann-json), SHA-256 implementation, threading between libe3 callbacks, the hook client and the
  inventory loop.
- Report style number and name in the definition.
