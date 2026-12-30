# E3 link option: ZMQ or POSIX

Status: approved by Helena on 2026-12-30.

## Why

ORCA uses libe3 over ZMQ, fixed in the code. libe3 also offers a POSIX link (plain sockets), where the operating system reports a closed connection. In the pilot of the consistency evaluation, stock libe3 over POSIX withdrew a crashed dApp in about 2 ms, and ORCA over ZMQ in 2.4 s.

With an option, ORCA can use either link, and the evaluation can show which results come from ORCA (identity) and which come from the link (detection speed).

## What changes for the user

One value in the ORCA chart, for the whole installation:

```yaml
gateway:
  e3Link: zmq   # or posix
```

- The default stays `zmq`, so nothing changes for existing installations.
- Any other value stops ORCA at start with a clear error.
- It is not a field of the DappManifest: all dApps of a node share one Gateway, and a Gateway serves one link.
- Changing the value restarts the Gateways and the dApps. The IDs stay.

## How

| Part | Change |
|---|---|
| ORCA chart and operator | value `gateway.e3Link`, flag `--gateway-e3-link` |
| Gateway Deployment | environment variable `GATEWAY_E3_LINK` |
| Gateway (`e3_server.cpp`) | sets the link layer and the socket names |
| HelmRelease of each dApp | Helm value `orca.e3Link`, next to `orca.e3TokenSecret` |
| Test dApp and its chart | passes the value on as `E3_LINK` |

Socket names in the shared directory: `setup`, `dapp_socket` and `e3_socket` for ZMQ as today, `e3` for POSIX. With different names, a dApp on the wrong link fails its setup and tries again.

The token, the fixed ID and the heartbeat work the same on both links. On POSIX the heartbeat still finds a dApp that hangs with its connection open. The ORCA patch of libe3 already handles a closed connection as a lost dApp, so no change to the patch is expected. This was read in the code and not run yet.

A dApp chart that ignores `orca.e3Link` keeps working on ZMQ only. The chart contract in `docs/design/dapp-lifecycle.md` gets this rule.

## Behavior to expect

| | ZMQ | POSIX |
|---|---|---|
| dApp crashes and stays down | leaves the list after 2 to 3 s | leaves within milliseconds |
| dApp crashes and returns within 3 s | the list does not change | leaves the list and returns, missing for the restart time |
| dApp hangs | leaves after 2 to 3 s | the same |
| IDs, uninvited dApp | kept, refused | kept, refused |

POSIX is not better in everything: the 3 s of ZMQ also hide short restarts from the RIC.

## Approaches considered

1. **One option per installation (proposed).** Smallest change, matches one Gateway per node.
2. **A field in the DappManifest.** The Gateway would have to serve both links at once. More code, no use case.
3. **Replace ZMQ by POSIX.** Less code, but loses the stable list on short restarts and the comparison between the links.

Not included: a grace period on POSIX that hides short restarts. It would mix the two behaviors and is a separate question.

## Tests

- Gateway tests of the E3 server run on both links: setup with token, refused token, fixed ID, lost heartbeat, release.
- New on POSIX: a closed connection removes the dApp well before the heartbeat timeout.
- Operator tests: the flag reaches the Gateway and the HelmRelease, an invalid value is refused.
- Live in the sandbox: both dApps ready on POSIX, one crash, one Gateway restart, one uninvited dApp, then back to ZMQ.

## Evaluation

ORCA over POSIX becomes a fourth configuration, `orca-posix`. The name `orca` stays for ZMQ, so the pilot data remain valid as they are.

1. Add the configuration to the runner and to the analysis in `ocudu-sandbox/eval/`.
2. Pilot of the new configuration: 18 runs, about 12 minutes.
3. Campaign with all four: 720 runs instead of 540, a little under 7 hours. All four run with the same images and the random wait before each fault.

The uninvited dApp of scenario 5 uses the link of the configuration under test.

The design and the plan of the evaluation (2026-12-27) get a short note that points here.

## Order of work

1. ORCA: option, tests, live check. Pull request after approval.
2. Evaluation: fourth configuration and its pilot.
3. Campaign, after a separate approval.
