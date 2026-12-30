# orca-test-dapp

A dApp that sets up over E3 with the token from ORCA, subscribes to the DU metrics of the Gateway and logs one line per indication. The source is in [`test-dapp/`](../../test-dapp).

It is also the example of the dApp chart contract, which [`docs/design/dapp-lifecycle.md`](../../docs/design/dapp-lifecycle.md) explains:

- Mount the Secret named by the Helm value `orca.e3TokenSecret` at `/var/run/orca/e3`, so the token is the file `/var/run/orca/e3/token`.
- Mount the node directory `/var/run/orca/e3-ipc` at the same path, read-only. It holds the E3 sockets of the Gateway, which a dApp only connects to.
- Pass the Helm value `orca.e3Link` (`zmq` or `posix`) to the dApp, here as the environment variable `E3_LINK`. A chart that ignores it works only while ORCA uses `zmq`.
- Any UID works: libe3 opens the sockets to every user, and the token decides who gets a session. This chart runs as 65532, like the Gateway.
- Run one replica with the `Recreate` strategy: a token belongs to one E3 session.

Build the image with `make test-dapp-docker-build IMG_TEST_DAPP=orca-test-dapp:m3`.
