# Gateway RAN Function: design

Status: draft v2 for Helena's approval (brainstorm of 2026-11-29, revised after the critical review in `.superpowers/gateway-critic-review.md`). Builds on `docs/design/dapp-lifecycle.md` (the ORCA side, merged in PR #10 and verified by the e2e console: 108 checks pass, no divergence).

## Intent

The Gateway RAN Function is the second contribution of the dissertation. The ORCA side of the dApp lifecycle is done and tested. What is missing is the RAN side: a Gateway that the Near-RT RIC can see, created and removed by ORCA at runtime without restarting the cell, that gives dApps real RAN data over E3, and that keeps the dApp inventory seen by the RIC consistent with ORCA's.

## Goals (in order)

0. **Spike (half a day, first): the RIC stores RIC Service Update.** From a throwaway E2 agent (dApp-flexric's agent already implements `e2_send_ric_service_update`, `dApp-flexric/src/agent/e2_agent.c:650`), send Added, Modified and Deleted to the sandbox RIC (e2mgr/e2term 6.0.7) and check what `GET /v1/nodeb/<name>` returns after each. If e2mgr ignores Modified, the verification of Goal 2 moves to RIC INDICATION Format 2 (see M1 below) before any OCUDU work is planned on that assumption.
1. **Milestone 1 (by 2026-12-06): the RAN Function is reachable.** When ORCA starts the Gateway pod next to the DU, the DU sends a RIC Service Update (E2AP §8.3.4, E2 Node initiated) adding the E2SM-DAPP RAN Function; the RIC acknowledges it in the RAN Functions Accepted List, and e2mgr lists it for the DU's E2 Node (`gnbd_001_001_00019b_0` in the sandbox). When ORCA removes the Gateway, the DU sends a RIC Service Update deleting it. The DU is never restarted.
2. **Milestone 2: the dApp list is real, with authentication.** A dApp enters the `DAppE3Subscription-List` of the RAN Function Definition only after an E3 Setup carrying a valid ORCA token and at least one E3 subscription (Helena, 2026-11-29: follow the design order Registered then Advertised). Each change is a RIC Service Update with the function in Modified (legal per E2AP §8.3.4.2, and what the reference framework does in `dApp-flexric/src/agent/e2_agent_api.c:135-178`). The Gateway writes `registered`/`advertised` following the 5-rule contract.
3. **Milestone 3: real RAN data over E3** (Helena, 2026-11-29: option 1 of the review's B2). The DU hook exports DU data (MAC/scheduler metrics already on OCUDU's metrics path, `lib/e2/common/e2_du_metrics_connector.cpp`) as an opaque E3 data stream; the Gateway registers a matching E3 service model with libe3, so a dApp subscribes to and receives real DU telemetry. This is what makes the Gateway a RAN Function and not only an E3 endpoint. Milestones 2 and 3 can be built together: Milestone 2 needs at least one E3 RAN Function to subscribe to, and Milestone 3 provides it.

## Non-goals

- An xApp consuming E2SM-DAPP (project 3). The xApp-facing channel (RIC INDICATION Format 2, "DAPP-E3-SUBSCRIPTION-MAP" report style, nGRG §4.5.1) is future work.
- dApp control actions into the DU (E3 control). Only telemetry in Milestone 3.
- The CU. Only the DU E2 Node hosts the Gateway in this work.
- E3 subscription expiry and refresh (nGRG §4.4.1/§4.4.2): not modeled; libe3 does not implement them.

## Anti-goals

- Restarting the DU (or the cell) to add, change or remove the Gateway.
- A dApp shown to the RIC that has not completed E3 Setup with a valid token.
- E2SM-DAPP knowledge in the DU. The DU-side code stays generic for E2 (it may know the E3 data it exports, which nGRG §3.3 treats as per-vendor anyway).
- The Gateway acting as its own E2 Node (rejected 2026-11-04).
- Calling E2SM-DAPP an O-RAN specification (see Terminology).

## Terminology

E2SM-DAPP is "the E2SM-DAPP custom service model of the dApp framework (nGRG RR-2025-05 §4.5, 'Custom Service Model'; ASN.1 in dApp-flexric)". It is not in the E2SM TS Table 5-2, and no normative E2 TS mentions dApps. Its OID `1.3.6.1.4.1.53148.1.1.255.3` uses an unallocated arc under O-RAN's enterprise number; it is kept for interoperability with dApp-flexric xApps and noted as such. `o-ran-specs/e2smdappe3sm.pdf` is a one-page figure, not a specification. The dApp ID field in E3 is `E3-SetupResponse.dAppIdentifier` (OPTIONAL).

## Current state (verified 2026-11-29)

- OCUDU (`~/projects/ocudu`, de11750b, the sandbox DU): E2 Setup, subscription, indication, control, removal, connection update; E2SM-KPM (RAN Function ID 2), RC (3), CCC. **No RIC Service Update, no RIC Service Query, no Reset handling** (`lib/e2/common/e2_impl.cpp:128-176`). ASN.1 for Service Update/Ack/Failure exists. Subscriptions are routed only for IDs with a local `e2sm_interface` (`e2_subscription_manager_impl.cpp:37-67`); accepted functions without a local interface are dropped (`e2sm_manager.cpp:39-45`). E2 Setup uses a hard-coded transaction ID 1 (`e2ap_asn1_helpers.h:83`).
- Sandbox baseline (2026-11-29, `ocudu-sandbox/NOTES.md`): e2mgr shows CU-CP `gnb_001_001_00019b` and DU `gnbd_001_001_00019b_0` CONNECTED, each with KPM (2) and RC (3).
- `dApp-libe3`: E3 RAN side. `E3-SetupRequest` has no authentication field and no extension marker (`messages/asn1/V1/e3ap-1.0.0.asn1:3-8`; same in dApp-library `e3.asn:3-8`). The agent self-assigns dApp IDs with no validation hook (`src/core/e3_interface.cpp:507-524`) and logs `dAppName` at INFO. Connectors bind under `ipc:///tmp/dapps/` (`zmq_connector.cpp:24`). E3 RAN Functions offered in the Setup Response come from the in-process `SmRegistry` (`e3_interface.cpp:529-544`).
- E3 dApp ID range `1..100` matches ORCA's; E2SM-DAPP `dapp-id` is wider. No conflict.
- ORCA: `orca-gateway-<node>` Deployment in `orca-system`, `nodeName`-pinned, SA `orca-gateway`, image from `--gateway-image`, no volumes yet.

## Spike result (Goal 0, 2026-11-29: passed)

From a throwaway Python E2 node (fake `gnb_999_099_000abc`, ocudu-sandbox `NOTES.md` 31d0bb0, report in `.superpowers/spike-ric-service-update.md`): e2mgr/e2term 6.0.7 acknowledge Added, Modified and Deleted in about 10 ms and e2mgr reflects each in under 0.25 s. `GET /v1/nodeb/<name>` returns `ranFunctions` with id, oid, revision (omitted when 0) and the definition as uppercase hex, so the stored E2SM-DAPP definition can be decoded straight from REST. Consequences for this design:
- The hook starts the external function at revision 1 (OCUDU sends 0 for KPM/RC).
- e2mgr's `connectionStatus` notices a dropped association only after 20 s to 2 min, so the Gateway leaving must always produce an explicit Deleted (as designed), never rely on connection loss.
- A new E2 Setup replaces the stored list: the hook must include ID 255 in every E2 Setup while a Gateway is registered (as designed).
- e2mgr never sent RIC Service Query in the spike; Query handling stays in scope because E2AP requires it, but it is not on the Milestone 1 path.
- e2mgr 6.0.7 cannot delete a gNB record; test E2 Nodes stay as DISCONNECTED entries. Use real node IDs or accept the leftovers.

## Approaches

- **A (picked by Helena): generic E2 hook in the DU, E2SM-DAPP and E3 policy in the Gateway pod.** The DU gains RIC Service Update/Query handling and a registry of external RAN Functions fed over a node-local Unix socket; the pod sends already encoded RAN Function Definitions. The pod also hosts the E3 agent (libe3); the DU only exports raw E3 data over the same channel (Milestone 3).
- B: E2SM-DAPP inside OCUDU like KPM/RC. Rejected: E2SM-DAPP changes would need DU rebuilds and restarts, contradicting ORCA's argument.
- C: the Gateway pod as its own E2 Node. Rejected on 2026-11-04.

### Compliance argument (for Ch.4/Ch.5)

1. **E2 side.** E2GAP §3.1 defines a RAN Function as "specific functionality in a E2 Node that supports one or more RIC Services exposed by the E2 Node". The function is announced by the E2 Node over its own SCTP association and Global E2 Node ID; process placement inside the E2 Node is an implementation choice that E2AP does not constrain.
2. **E3 side.** nGRG §4.2 places the E3 agent "within the RAN function". Here the E3 agent is split into a policy/control part (Gateway pod: setup, authentication, subscriptions, dApp list) and a RAN-access part (DU hook: data export). This departs from a single in-process agent; the reason is that ORCA must create and remove the Gateway without restarting the cell. The cost is the extra IPC hop between the DU and the Gateway, which nGRG §4.3 already assumes between agent and dApps (shared memory or FIFO).

## Design

### Components

1. **E2 external RAN Function hook (OCUDU, DU).**
   - Unix socket server per E2 Node component: `/var/run/orca/e2/du.sock` (hostPath `/var/run/orca/e2` on the DU node). Directory mode 0750, peer checked with `SO_PEERCRED` against the Gateway's UID/GID, and an OID allow-list (only E2SM-DAPP). On connect the hook sends `Hello{globalE2NodeId, e2State}`.
   - Registry of external RAN Functions. The hook owns the RAN Function ID (fixed 255 for E2SM-DAPP, stable across Gateway restarts) and the revision (monotonic, mod 4096, E2AP §9.2.24); it ignores client revisions.
   - RIC Service Update procedure: one outstanding procedure at a time with its own transaction ID, coalescing pending changes (last definition wins). Outcomes per function: confirmed(revision), rejected(cause) (Rejected List, or Accepted with Modification, which E2SM-DAPP does not use), pending(e2_down | time_to_wait) honoring Time To Wait (§8.3.4.3, §9.2.5). On Failure both sides keep their previous data (§8.3.4.3): the hook reports the old revision as still in force.
   - E2 Setup: the registry's functions are included; after a successful setup the hook sends `Resynced{revision}` to the client, and `Lost` when E2 drops (the client treats `Lost` as "nothing advertised").
   - RIC Service Query (§8.3.4A): answered with a Service Update carrying the full current list.
   - RIC Subscription / Control for an external function ID: a forwarding `e2sm_interface` registered for ID 255 rejects them for now with a cause (e.g. `ricService / function-not-required`), with a defined extension point to forward the opaque bytes to the owner socket later. On Deleted, the hook sends RIC Subscription Delete Required (§8.2.2A) for any subscription it accepted (none while it rejects all).
   - Gateway disconnect: after a 3 s grace period without reconnection by the same owner, the hook sends Deleted. A Gateway restart within the grace period is not visible to the RIC.
2. **DU E3 data export (OCUDU, DU, Milestone 3).** The same socket carries a publish stream of DU metrics in a fixed, versioned binary layout (subset of the metrics OCUDU already produces for E2SM-KPM and the metrics connector), at a configurable period. The hook does not know dApps.
3. **Gateway pod (C++, `orca/gateway/`).**
   - E2 client: `Register` on start with the E2SM-DAPP definition (APER, asn1c code from dApp-flexric), `Modify` on list changes, reconnect with backoff.
   - E3 agent: libe3, forked (see E3AP extension). Endpoints under `/var/run/orca/e3-ipc/` (hostPath shared with dApp pods; group shared by Gateway and dApps). An `on_setup_request` callback validates the token against `tokenHash` (SHA-256) and returns the reserved dApp ID; unknown tokens are rejected. `dAppName` is not logged at INFO.
   - E3 service model for Milestone 3: a "DU metrics" E3SM registered in libe3's `SmRegistry`, fed from the hook's data stream.
   - Inventory loop: libcurl + JSON, list + watch of `DappInventory/<node>`, status patches with `resourceVersion`, the 5 rules. Writes `status.e2NodeId` from `Hello`.
   - Advertising: a dApp is put in the list after E3 Setup and its first E3 subscription; `advertised: true` only on `confirmed` for a revision that contains it; withdrawal keeps the status entry until a confirmed revision without it (rule 2, so ORCA's `WaitingForWithdraw` covers rejected/pending).
   - Readiness: Ready after rule 5 and after the hook accepted the registration locally (not after the RIC ack), so RIC downtime does not block deployments; `Advertised` captures the RIC side.
4. **E3AP extension (dApp-libe3 and dApp-library forks).** `E3-SetupRequest` gains an extension marker and `authToken OCTET STRING OPTIONAL`; `e3apProtocolVersion` is bumped. The Python library reads the token from `/var/run/orca/e3/token` (the Secret mount, in-pod path, distinct from the hostPath IPC directory) and sends it. Dissertation: nGRG §3.4 asks for dApp authentication but defines no mechanism; E3AP was extended.
5. **ORCA changes.** Gateway Deployment mounts hostPaths `/var/run/orca/e2` and `/var/run/orca/e3-ipc` (`DirectoryOrCreate`), sets the node name via the Downward API, runs with the agreed UID/GID. DappInventory status gains `e2NodeId`. The dApp chart contract gains the `e3-ipc` hostPath mount next to `orca.e3TokenSecret`. Gateway image `ghcr.io/pedromartinssouza/orca-gateway` built from `orca/gateway/`.
6. **Sandbox changes.** DU pod mounts `/var/run/orca/e2`; DU image rebuilt from the OCUDU branch; `bootstrap.sh` gains an `orca` step (`ORCA_SOURCE=local`); a test dApp chart (Python, dApp-library fork) that subscribes to the DU metrics E3SM.

### Socket protocol (hook <-> Gateway)

Length-prefixed frames (4-byte length, 1-byte type, 1-byte version) over SOCK_STREAM. Hook to client: `Hello`, `Result{ranFunctionId, outcome, revision, cause}`, `Resynced`, `Lost`, `Data{seq, payload}`. Client to hook: `Register{oid, definition}`, `Modify{ranFunctionId, definition}`, `Deregister{ranFunctionId}`, `Subscribe{stream, period}`. No protobuf. Exact layout left to the builder.

### Verification

- Goal 0: e2mgr output after each message from the spike agent, recorded in `ocudu-sandbox/NOTES.md`.
- Milestone 1: e2mgr `GET /v1/nodeb/gnbd_001_001_00019b_0` lists ID 255 with the E2SM-DAPP OID while a Gateway runs and not after it is gone; DU restart count unchanged; `status.e2NodeId` matches.
- Milestone 2/3: the stored RAN Function Definition (decoded with the E2SM-DAPP ASN.1) lists exactly the dApps that are `advertised` in the DappInventory; a dApp with a wrong token is rejected and never listed; the test dApp receives DU metrics; the e2e console scenarios run against the real Gateway on the sandbox (auto mode off).

## Risks

- Goal 0 may show that e2mgr 6.0.7 ignores Modified or Deleted (then verification moves to the indication path).
- OCUDU E2 agent changes (Service Update, Query, forwarding `e2sm_interface`, runtime registry) touch code shared with KPM/RC; KPM must keep working (sandbox `validate.sh`).
- Forking libe3 and dApp-library E3AP; keeping APER compatible.
- Time: Milestone 1 by 2026-12-06 assumes Goal 0 passes on day 1.

## Left to the builder

- Frame layout and error codes; the metrics layout of the data stream.
- Placement of the new OCUDU procedures (next to `e2ap_connection_update_procedure`).
- Gateway internal structure, JSON library, asn1c build integration.
