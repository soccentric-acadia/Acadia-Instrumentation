# Acadia-Instrumentation

## Overview

Acadia-Instrumentation is a C++17 on-device management and observability suite for embedded Linux. A hub daemon, `istate`, and nine spoke daemons talk gRPC over Unix sockets, each with a `_ctrl` command-line tool.

## How it fits

![How Acadia-Instrumentation fits in](docs/diagrams/system.drawio.svg)

meta-acadia builds it into the device image. The validation suite in the Acadia repository checks it over SSH on a flashed device.

## Getting started

See [Getting started](docs/getting-started.md).

More detail: [overview](docs/overview.md).

## License

Dual licensed: AGPL-3.0-only ([LICENSE](LICENSE)) or a [proprietary license](LICENSE-PROPRIETARY.md). Third-party code keeps its own license.
