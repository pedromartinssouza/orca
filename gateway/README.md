# Gateway

The Gateway runs next to an O-DU and registers the E2SM-DAPP RAN Function with the DU's E2 hook over a Unix socket. The DU announces the function to the Near-RT RIC. The RAN Function Definition lists the dApps that are in the node's DappInventory, set up over E3 with their token, alive, and subscribed to an E3 RAN function. The Gateway reports them in the DappInventory status, and forwards the DU cell metrics to subscribed dApps (E3 RAN function 1, telemetry 1). ORCA creates and removes the Gateway pod.

| Setting | Default | Use |
|---|---|---|
| `GATEWAY_E2_SOCKET` | `/var/run/orca/e2/du.sock` | Socket of the DU |
| `NODE_NAME` | none, required | Node, and name of its DappInventory |
| `GATEWAY_E3_IPC_DIR` | `/var/run/orca/e3-ipc` | Directory of the E3 sockets, shared with the dApps. It must exist |
| `GATEWAY_E3_LINK` | `zmq` | E3 link of all dApps of the node, `zmq` or `posix`. On `posix` a dApp is also withdrawn as soon as its connection closes |
| `GATEWAY_HEARTBEAT_TIMEOUT_MS` | `3000` | A dApp silent for this long is withdrawn |
| `GATEWAY_API_SERVER` | `https://kubernetes.default.svc` | Kubernetes API, used with the pod's ServiceAccount |

`/gateway --check-ready` exits 0 while the registration is confirmed by the RIC or pending and the status left by the previous Gateway is reset, and 1 otherwise. State changes are logged as `event=<name> dapp=<id>` lines, never with a token. On SIGTERM the Gateway exits without deregistering. The DU withdraws the function if no Gateway connects within 3 s.

`/gateway --prepare-ipc-dir` gives `GATEWAY_E3_IPC_DIR` to UID and GID 65532. ORCA runs it as root in an init container, because the kubelet creates the directory for root.

## Build and test

Everything runs inside Docker, which provides asn1c:

```sh
make gateway-test
make gateway-docker-build IMG_GATEWAY=orca-gateway:m3
```

## ASN.1 source

`asn1/e2sm_dapp_v0_standard.asn` is an unmodified copy of `dApp-flexric/src/sm/dapp_sm/ie/asn/e2sm_dapp_v0_standard.asn` from [wineslab/dApp-framework](https://github.com/wineslab/dApp-framework) at commit `62115e0`. That directory is under the OAI Public License, Version 1.1, copied in `asn1/LICENSE`. The rest of ORCA is under the Apache License 2.0.
