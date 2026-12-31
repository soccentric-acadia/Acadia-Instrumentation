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

- The HQ session stays disabled unless `INSTR_HQ_TARGET` is set or the `hq.sock` bridge exists; the code notes that the `HqPeer` path has no HQ-side server.
