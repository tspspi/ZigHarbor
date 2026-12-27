# ZigHarbor

ZigHarbor is a C99 Zigbee coordinator application for FreeBSD and Linux,
using TI Z-Stack ZNP. The current development target is a simulated contact
and motion sensor network.

## Build and exercise the simulation

Use GNU Make (`gmake` on FreeBSD), a C compiler, pkg-config, libmicrohttpd,
and libmosquitto. The cJSON source is included. The integration fixtures also
use curl and the Mosquitto broker and client executables to run a private
loopback test broker.

With Python 3, Chromium or Chrome, and ChromeDriver already available,
`gmake test-browser` runs the dashboard in a temporary local browser session.
It checks that the dashboard, REST, MCP, and CLI report the same commissioning
deadline and closed state.

```sh
gmake
gmake test
build/zigharbord -c examples/development.json
```

Open [the dashboard](http://127.0.0.1:8080/) or use the CLI from another
terminal.

```sh
build/zigharborctl status
build/zigharborctl join-open
build/zigharborctl join-status
build/zigharborctl join-close
```

The example binds to loopback, uses local JSON files in `state`, and has MQTT
and MCP disabled initially. With a broker configured, simulated state can
publish to `zigharbor/00124b0000000001/state` and
`zigharbor/00124b0000000002/state`. The two nodes report synthetic contact and
motion readings after commissioning. The dashboard's **Coordinator and configuration**
panel provides confirmed startup actions and portable configuration backup and
restore. Serial mode can resume, adopt, or provision a Z-Stack 3.x coordinator.
The startup flows were exercised with a simulated ZNP peer over a serial
pseudo-terminal. Physical ZBDongle-P firmware, USB and RF verification remain
separate.

The root build honors `PREFIX` and `DESTDIR` for install staging. The
[FreeBSD port overlay](ports/net/zigharbor/README.md) is prepared for the
first published GitHub source revision.

## Sanitizers and static analysis

```sh
gmake test-asan
gmake test-ubsan
gmake test-eva
gmake test-wp
```

`test-asan` and `test-ubsan` run the core and integration fixtures in separate
build directories. They instrument the ZigHarbor binaries and the bundled
cJSON with the selected compiler's sanitizer runtime. Use
`gmake test-sanitizers` to run both.

`test-eva` uses Frama-C Eva to analyze the MT framing and link code with
the harness in `tests/eva_mt.c`. It checks encoding bounds, a fragmented
maximum-size frame, malformed frames, reply dispatch, timeout, and reconnect.
Eva alarms fail the target. The analysis covers the harness scenarios in
`src/mt.c`. WP checks the encoding and overlapping-copy contracts that Eva
cannot discharge. Set `FRAMA_C` if the executable is outside `PATH`.

`test-wp` checks the ACSL contracts and generated runtime-error guards for
MT encoding and buffer operations, IEEE address conversion, MQTT topic path
validation, and joined-node lookup. It requires Frama-C and the
provers configured in Why3. The default `WP_PROVERS` is `alt-ergo,z3`. The
target records the proof results in `build/wp.log` and fails if an
obligation remains unproved. The proofs apply to these functions under their documented
preconditions. The runtime suites exercise the rest of the daemon.

- [Configuration](docs/CONFIGURATION.md)
- [Design](docs/DESIGN.md)
- [Implementation plan](docs/IMPLEMENTATION.md)
- [C module diagram](docs/modules.svg)
