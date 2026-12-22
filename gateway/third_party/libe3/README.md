# libe3 with the ORCA patch

The Gateway speaks E3AP to its dApps with [wineslab/libe3](https://github.com/wineslab/libe3) at commit `8c4634a7eb7eb68122c452e5a18f1e1917b8ac59`. The Dockerfile clones that commit, applies `orca.patch` and installs the result. libe3's own tests, including the ones the patch adds, run in the `test` target (`make gateway-test`).

Both peers need the patch: the E3AP ASN.1 has no extension marker, so a stock libe3 cannot decode the new fields.

## What the patch adds

- `authToken` (optional) in `E3-SetupRequest`, exposed as `E3Config::auth_token` (dApp role) and `SetupRequest::auth_token`.
- `E3Config::setup_validator` (RAN role): returns the dApp ID to assign, or `nullopt` to reject the setup. A stale registration under the same ID is replaced.
- `E3-Heartbeat` as `E3-PDU` choice `heartbeat [11]`. A set-up dApp sends one every `E3Config::heartbeat_period` (default 1 s). The RAN unregisters a dApp silent for `E3Config::heartbeat_timeout` (default 3 s). A heartbeat from an unknown ID is answered with a `ReleaseMessage`.
- `DAppEvent` and `E3Agent::set_dapp_event_handler` (RAN role): `REGISTERED`, `SUBSCRIBED`, `UNSUBSCRIBED`, `RELEASED`, `TIMED_OUT`.
- `E3Agent::release_dapp(id)` (RAN role): sends a `ReleaseMessage` and unregisters the dApp. `E3Agent::is_setup()` (dApp role) turns false when the RAN releases the dApp, which can then `stop()` and `start()` to set up again.
- The dApp role now records its subscriptions, so `unsubscribe()` works. Upstream never filled that state.

## The upstream bug it fixes

When `register_dapp()` failed, `handle_setup_request` still encoded the negative `SetupResponse` with `dAppIdentifier = 0`. That is outside `E3-DAppID (1..100)`, the encoder failed and the dApp got no reply at all, only a timeout. The patch omits `dAppIdentifier` from a negative response. `wait_for_setup()` also returned success on a negative response, and now returns `CONNECTION_FAILED`.

## Regenerating the patch

Apply it to a checkout of the commit above, edit, then `git diff -U1 > orca.patch`.
