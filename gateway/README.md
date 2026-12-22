# Gateway

The Gateway runs next to an O-DU and registers the E2SM-DAPP RAN Function with the DU's E2 hook over a Unix socket. The DU announces the function to the Near-RT RIC. ORCA creates and removes the Gateway pod.

| Setting | Default | Use |
|---|---|---|
| `GATEWAY_E2_SOCKET` | `/var/run/orca/e2/du.sock` | Socket of the DU |
| `NODE_NAME` | none | Logged at startup |

`/gateway --check-ready` exits 0 while the registration is confirmed by the RIC or pending, and 1 otherwise. On SIGTERM the Gateway exits without deregistering. The DU withdraws the function if no Gateway connects within 3 s.

## Build and test

Everything runs inside Docker, which provides asn1c:

```sh
make gateway-test
make gateway-docker-build IMG_GATEWAY=orca-gateway:m1
```

## ASN.1 source

`asn1/e2sm_dapp_v0_standard.asn` is an unmodified copy of `dApp-flexric/src/sm/dapp_sm/ie/asn/e2sm_dapp_v0_standard.asn` from [wineslab/dApp-framework](https://github.com/wineslab/dApp-framework) at commit `62115e0`. That directory is under the OAI Public License, Version 1.1, copied in `asn1/LICENSE`. The rest of ORCA is under the Apache License 2.0.
