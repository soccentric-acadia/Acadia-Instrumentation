# Getting started with Acadia-Instrumentation

## Prerequisites

- Docker (`make setup` checks access). Native builds need a C++17 compiler, CMake and protobuf/gRPC.

## Build

```bash
make setup
make build
```

All `make` targets run in the Docker build container by default; pass
`BUILD_IN_DOCKER=0` to run the same commands with the host toolchain.

## Run

On a device the image starts `instr-istate.service`, which orchestrates the spokes. On a build host, after `make build`, the integration harness runs the whole topology on a simulated platform (see [overview](overview.md)).

## Test

```bash
make test
make check-format
make tidy
```

## Troubleshooting

- The device's HQ egress is the Configuration process (the Acadia-HQ `AgentLink` agent), which subscribes to this hub's `ConfigurationApi.StreamDeviceData`. istate's legacy `HqPeer` session is disabled by default (set `INSTR_HQ_PEER=1` to enable it); `INSTR_HQ_TARGET` still overrides the target for that path.
