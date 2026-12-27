# libe3 with the ORCA patch

The Gateway speaks E3AP to its dApps with [wineslab/libe3](https://github.com/wineslab/libe3) 0.7.1, commit `f36265a315`. The Dockerfile clones that commit, applies `orca.patch` and installs the result. libe3's own tests, including the ones the patch adds, run in the `test` target (`make gateway-test`).

The patch keeps the messages compatible: an unpatched libe3 of the same version reads a setup request that carries a token, and the patched one reads a setup request without it. An unpatched RAN logs an error for each heartbeat and drops it.

## What the patch adds

Everything is off by default, so without the new settings the library behaves like upstream.

- `authToken` (optional) in `E3-SetupRequest`, exposed as `E3Config::auth_token` (dApp role) and `SetupRequest::auth_token`.
- `E3Config::setup_validator` (RAN role): returns the dApp ID to assign, or `nullopt` to refuse the setup with the cause `authorizationRejected`. A stale registration under the same ID is replaced.
- `E3-Heartbeat` as `E3-PDU` choice `heartbeat [12]`. With `E3Config::heartbeat_period`, a set-up dApp sends one per period. With `E3Config::heartbeat_timeout`, the RAN unregisters a dApp that sent nothing for that long. A heartbeat from an unknown ID is answered with a `ReleaseMessage`. The idle time of upstream (`dapp_idle_timeout_s`) has a resolution of seconds, and a dApp that only listens sends nothing to reset it.
- `DAppEvent` and `E3Agent::set_dapp_event_handler` (RAN role): `REGISTERED`, `SUBSCRIBED`, `UNSUBSCRIBED`, `RELEASED`, `TIMED_OUT`.
- `E3Agent::release_dapp(id)` (RAN role): sends a `ReleaseMessage` and unregisters the dApp.

The token and the heartbeat exist only in the ASN.1 encoding, the one the Gateway uses.

## Regenerating the patch

Apply it to a checkout of the commit above, edit, then `git diff -U1 > orca.patch`.
