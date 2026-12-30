# E3 Link Option Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** One ORCA setting selects ZMQ or POSIX as the E3 link of all Gateways and dApps, and the evaluation measures ORCA on both.

**Architecture:** The operator gets a flag and passes the link to the Gateway (environment variable) and to every dApp chart (Helm value). Gateway and test dApp turn it into a libe3 link layer and socket names. The evaluation runner gets a fourth configuration, `orca-posix`, and switches the link with `helm upgrade`.

**Tech Stack:** Go (controller-runtime, envtest), C++20 (libe3 0.7.1 with the ORCA patch), Helm, Python.

**Spec:** `docs/superpowers/specs/2026-12-30-e3-link-option-design.md`

## Global Constraints

- Values are exactly `zmq` and `posix`. The default is `zmq`. Any other value stops the program at start with an error that names both.
- The link is per installation, never a field of the DappManifest.
- Socket names in the IPC directory: `setup`, `dapp_socket`, `e3_socket` for ZMQ, `e3` for POSIX.
- Token, fixed ID and heartbeat (1 s period, 3 s timeout) are the same on both links.
- No change to `gateway/third_party/libe3/orca.patch`. If a test shows that one is needed, stop and report.
- Every kubectl and helm call names the context `kind-ocudu-sandbox`.
- No em dashes. Commits as Pedro Martins Souza, no push without approval.
- Stop and report after each task.

## Review Focus

- A dApp that hangs on POSIX with its connection open must still leave after the heartbeat timeout (Task 1).
- A Gateway restart on POSIX: the dApp must notice the closed connection and set up again by itself (Task 3, live).
- A crashed dApp that returns on POSIX gets its fixed ID back while the withdrawal is still on its way to the RIC (Task 1).
- Changing the link of a running installation: Gateway and dApps restart in any order and end on the same link (Task 3, live).
- A dApp on the wrong link must fail its setup and must not disturb the others (Task 3, live).

---

### Task 1: Gateway on both links

**Files:**
- Modify: `gateway/src/e3_server.{h,cpp}`, `gateway/src/main.cpp`, `gateway/src/core.cpp:130`, `gateway/CMakeLists.txt`, `gateway/README.md`
- Test: `gateway/test/e3_test.cpp`, `gateway/test/core_test.cpp` (only the event name)

**Interfaces:**
- Produces: environment variable `GATEWAY_E3_LINK`; constructor `e3_server(libe3::E3LinkLayer link, std::string ipc_dir, ...)`, the rest unchanged.

- [ ] **Step 1: Write the failing tests.** `e3_test` reads its link from `GATEWAY_E3_LINK` (the Gateway it starts inherits it), and `struct dapp` uses the matching link layer and socket names. CMake registers it twice, and the runs must not overlap because they share `/tmp/gateway_test_e3`:

```cmake
foreach(link zmq posix)
  add_test(NAME e3_test_${link} COMMAND e3_test $<TARGET_FILE:gateway>)
  set_tests_properties(e3_test_${link} PROPERTIES ENVIRONMENT GATEWAY_E3_LINK=${link} RUN_SERIAL TRUE)
endforeach()
```

  All tests run on both links except these:
  - ZMQ only: `restarted_dapp_stays_advertised`, `restarted_dapp_without_subscription_is_withdrawn`, and the check of `missed its heartbeat deadline` in `dapp_killed_is_withdrawn`.
  - POSIX only, new `closed_connection_is_withdrawn_at_once`: default timeout of 3 s, `d.reset()`, `expect(modify_frame({}))` within 500 ms.
  - POSIX only, new `restarted_dapp_is_advertised_again`: `d.reset()`, then a new `dapp("tok")` before the withdrawal is confirmed. It gets ID 5, and after its subscription the Gateway sends `modify_frame({{5, {1}}})`.
  - Both, new `silent_dapp_is_withdrawn`: a `dapp` with `heartbeat_period = 0` and its connection open, timeout of 500 ms, withdrawn within 1500 ms.
  - Both, new `unknown_link_is_refused`: the Gateway with `GATEWAY_E3_LINK=tcp` exits with a status other than 0.

- [ ] **Step 2:** Run `make gateway-test`. Expected: `e3_test_posix` and `unknown_link_is_refused` FAIL.
- [ ] **Step 3: Implement.** `main.cpp` parses the variable next to `GATEWAY_HEARTBEAT_TIMEOUT_MS`, error text `GATEWAY_E3_LINK must be zmq or posix`. `make_config` sets `link_layer` and the endpoints.
- [ ] **Step 4:** Rename the log event `heartbeat_timeout` to `dapp_lost` (`core.cpp:130` and the tests that name it), because on POSIX it also reports a closed connection.
- [ ] **Step 5:** Run `make gateway-test`. Expected: all PASS, 5 test programs plus those of libe3.
- [ ] **Step 6:** Add the variable to `gateway/README.md` and commit: `feat(gateway): select the E3 link`.

### Task 2: Operator, charts and test dApp

**Files:**
- Modify: `cmd/main.go`, `internal/controller/dappmanifest_controller.go`, `internal/controller/gateway.go`, `charts/orca/values.yaml`, `charts/orca/templates/deployment.yaml`, `charts/orca-test-dapp/{values.yaml,README.md,templates/deployment.yaml}`, `test-dapp/src/main.cpp`, `docs/design/dapp-lifecycle.md`
- Test: `internal/controller/gateway_test.go`, `internal/controller/dappmanifest_controller_test.go`

**Interfaces:**
- Consumes: `GATEWAY_E3_LINK` of Task 1.
- Produces: chart value `gateway.e3Link`, flag `--gateway-e3-link` (default `zmq`), reconciler field `GatewayE3Link string`, dApp chart value `orca.e3Link`, dApp environment variable `E3_LINK` (default `zmq`).

- [ ] **Step 1: Write the failing tests.** Both reconcilers in the tests get `GatewayE3Link: "posix"`. Assert that the Gateway container has `corev1.EnvVar{Name: "GATEWAY_E3_LINK", Value: "posix"}`, that the HelmRelease values have `values["orca"]["e3Link"] == "posix"`, and that `e3TokenSecret` is still there. Also assert that a changed `GatewayE3Link` updates an existing Deployment.
- [ ] **Step 2:** Run `make test`. Expected: compile error, unknown field `GatewayE3Link`.
- [ ] **Step 3: Implement** flag, field, environment variable (`upsert`, like the others) and Helm value. `main.go` refuses other values next to the check of `--gateway-image`: `--gateway-e3-link must be zmq or posix`.
- [ ] **Step 4:** Charts: `gateway.e3Link: zmq` becomes the flag. The test dApp chart has `orca.e3Link: zmq` and sets `E3_LINK`.
- [ ] **Step 5:** Test dApp: `run_session` takes the link, `main` reads `E3_LINK` and exits with status 2 and `E3_LINK must be zmq or posix` on another value.
- [ ] **Step 6:** Run `make test`, `make lint`, `make test-dapp-test`, and check the rendered flag:

```bash
helm template orca charts/orca --set gateway.e3Link=posix | grep -- --gateway-e3-link=posix
helm template d charts/orca-test-dapp --set orca.e3TokenSecret=s --set orca.e3Link=posix | grep -A1 E3_LINK
```

  Expected: all pass, and both commands print the value `posix`.
- [ ] **Step 7:** Add the rule to the chart contract in `docs/design/dapp-lifecycle.md` and in the README of the test dApp chart: a chart passes `orca.e3Link` to the dApp, and one that does not works only on ZMQ. Commit: `feat: option gateway.e3Link for ZMQ or POSIX`.

### Task 3: Live check in the sandbox

**Files:** Modify: `ocudu-sandbox/NOTES.md`

- [ ] **Step 1:** Run `validate.sh` (14 PASS), then rebuild the images and install ORCA with `./bootstrap.sh orca`. Both DappManifests Ready on ZMQ.
- [ ] **Step 2:** Change the link with the dApps running:

```bash
helm --kube-context kind-ocudu-sandbox -n orca-system upgrade orca charts/orca --reuse-values --set gateway.e3Link=posix --wait
```

  Expected: Gateway and both dApps restart, both DappManifests are Ready again with the same IDs, and the RIC lists `{1, 2}`.
- [ ] **Step 3:** One of each on POSIX, read from the e2mgr log: `kill -9` of dApp a (leaves in less than 100 ms, returns with ID 1), Gateway restart (both return with their IDs), reference dApp without a token on POSIX (never listed), the same on ZMQ (setup fails, dApps a and b not affected).
- [ ] **Step 4:** Back to `zmq` with the same command. Both Ready, same IDs. Write the times to `NOTES.md` and commit there.
- [ ] **Step 5:** Report. Push and pull request in `orca` only after approval.

### Task 4: Fourth configuration in the evaluation

**Files:**
- Modify: `ocudu-sandbox/eval/{run.py,analyze.py,README.md}`, `ocudu-sandbox/docs/superpowers/{specs,plans}/2026-12-27-consistency-evaluation*.md` (a note that points to the design)
- Test: `ocudu-sandbox/eval/test_eval.py`

**Interfaces:**
- Consumes: chart value `gateway.e3Link`.
- Produces: configuration name `orca-posix` in file names, `runs.csv` and tables (`ORCA POSIX`). `orca` stays the name for ZMQ.

- [ ] **Step 1: Write the failing tests.** `layout("orca-posix") == ORCA`. `link("orca") == link("ref-zmq") == "zmq"` and `link("orca-posix") == link("ref-posix") == "posix"`. With `kubectl` and `helm` mocked, `switch_to("orca-posix")` deletes the DappManifests before it calls helm with `gateway.e3Link=posix`. The uninvited dApp gets `E3_LINK=posix` and the IPC directory of ORCA. The analysis has a column for `orca-posix`.
- [ ] **Step 2:** Run `eval/.venv/bin/python -m unittest eval/test_eval.py`. Expected: FAIL.
- [ ] **Step 3: Implement.** One function `link(config: str) -> str`, and `config.startswith("orca")` in place of `config == "orca"`. `switch_to` always removes the DappManifests and waits until the Gateway is gone. For both ORCA configurations it then removes the reference and runs the `helm upgrade` of Task 3 with `gateway.e3Link=<link>`, from `$ORCA_DIR/charts/orca` with the same default as in `bootstrap.sh`.
- [ ] **Step 4:** Run the tests again. Expected: PASS.
- [ ] **Step 5:** Rebuild the reference images, because they include code of the Gateway, then run the pilot: `eval/run.py --campaign pilot-posix --runs 3 --config orca-posix`. Expected: 18 runs, none invalid, about 12 minutes. Compare with the table "Behavior to expect" of the design.
- [ ] **Step 6:** One round of all four: `eval/run.py --campaign smoke4 --runs 1`. Expected: 24 runs, none invalid. This checks the changes between configurations.
- [ ] **Step 7:** Leave the sandbox on ZMQ, write the results to `NOTES.md`, commit. Report, and ask for the campaign of 720 runs.
