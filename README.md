# ZigHarbor

__NOTE:__ This project is work in progress, only one sensor type has been tested till now

![ZigHarbor logo](docs/logo.png)

ZigHarbor runs a local Zigbee coordinator and publishes device state to
MQTT. The daemon and command-line client are written in C99 for FreeBSD and
Linux. The coordinator connects over a serial port using TI Z-Stack ZNP.
Network formation, restart recovery, and a physical contact sensor have been
tested on FreeBSD with a SONOFF ZBDongle-P (`CC2652P`, firmware build 20210708).

## Features

* Resume a saved network, adopt the network already on the coordinator or
  form a fresh network on a blank coordinator. Select the radio by serial
  device path or USB serial number.
* Commission devices from the web interface, REST, MCP, or the CLI. The web
  interface supports accepting, rejecting, removing, and pairing a device
  again. Device profiles currently cover IAS contact and motion sensors
  and occupancy sensors.
* Display the latest reading and its timestamp, battery percentage and
  voltage when reported, and low-battery and tamper flags. Enable message
  tracing per device from the dashboard.
* Publish JSON state and events via MQTT 3.1.1. Configure the base topic,
  each device's topic, and state retention independently.
* Store network identity and one JSON record per device on disk. Set a
  label and location for each device and export or restore the configuration
  and inventory from the dashboard.
* Serve the web interface and REST on TCP or a Unix domain socket. Optionally
  enable Streamable HTTP MCP with permissions per API key.

## Building

The build requires a C99 compiler, GNU Make, `pkg-config`, `libmosquitto`, and
`libmicrohttpd`. The `cJSON` source is included in the repository.

```sh
gmake
```

On Linux, use `make` if it is GNU Make. The binaries are
`build/zigharbord` and `build/zigharborctl`. The `install` target honors
`PREFIX` and `DESTDIR`. See the [FreeBSD port overlay](ports/net/zigharbor/README.md)
for the source-release packaging steps.

## Configuration and launch

Connect the coordinator and make sure the user running the daemon can open
its serial device for reading and writing. Create `state/zigharbor.json`
from the repository root. Replace the sample path with the actual device
(for example `/dev/cuaU0` on FreeBSD or `/dev/ttyUSB0` on Linux).

```sh
mkdir -p state
```

```json
{
  "version": 1,
  "state_dir": "state/coordinator",
  "web_dir": "web",
  "serial": {
    "mode": "serial",
    "path": "/dev/cuaU0",
    "baud": 115200,
    "data_bits": 8,
    "parity": "none",
    "stop_bits": 1,
    "flow_control": false
  },
  "http": {
    "address": "127.0.0.1",
    "port": 8080,
    "auth": "none"
  }
}
```

Start the daemon in the foreground.

```sh
build/zigharbord -c state/zigharbor.json
```

Open [the dashboard](http://127.0.0.1:8080/). On first startup, open
**Coordinator and configuration**. Use **Form fresh network** for a blank
coordinator, or **Adopt existing network** if you want to use the network
already on the radio. Follow the confirmation prompt in the dashboard.
Subsequent starts use the saved network identity. Keep a separate
`state_dir` for each network.

Once the coordinator is ready, open the 60-second commissioning window
and put the sensor into pairing mode. ZigHarbor interviews it under
**Pending devices**. Select **Accept** to add it to the managed inventory
and enable its MQTT publication. Pending devices have already joined
the Zigbee network. To bring back a removed or rejected device, select
**Allow pairing again** before opening a new commissioning window.

The CLI can check status and operate the same commissioning window.

```sh
build/zigharborctl status
build/zigharborctl join-open
build/zigharborctl join-status
build/zigharborctl join-close
```

The example binds to loopback. For access through an authenticated reverse
proxy, configure a restricted Unix domain socket. Use `zigharborctl -s <socket>`
for a daemon listening on that socket. Send `SIGHUP` to reload the daemon
JSON configuration. For all settings, see [Configuration](docs/CONFIGURATION.md).

## REST API

The REST API uses the same listener as the web interface. To inspect the
network or list devices from the host running the daemon, use curl.

```sh
curl -fsS http://127.0.0.1:8080/api/v1/status
curl -fsS http://127.0.0.1:8080/api/v1/nodes
```

Use `/api/v1/join-window` for commissioning and
`/api/v1/nodes/<ieee>/admission` to accept, reject, remove, or allow a
device to pair again. See the [REST request formats](docs/CONFIGURATION.md#device-approval-and-removal).

## MCP

MCP is optional and uses Streamable HTTP. From the repository root, create a
private key file for a read-only client.

```sh
mkdir -p state
(umask 077; set -C; openssl rand -hex 32 > state/mcp-reader.key)
```

Add the `mcp` object inside the existing `http` section of
`state/zigharbor.json`.

```json
{
  "http": {
    "address": "127.0.0.1",
    "port": 8080,
    "auth": "none",
    "mcp": {
      "enabled": true,
      "keys": [
        {
          "name": "reader",
          "file": "state/mcp-reader.key",
          "permissions": ["device.read"]
        }
      ]
    }
  }
}
```

Start the daemon with this configuration or send `SIGHUP` to reload it.
Configure your MCP client to use Streamable HTTP at
`http://127.0.0.1:8080/mcp?api_key=<key>`, replacing `<key>` with the
contents of the key file. You can list the available tools from the command
line.

```sh
printf 'url = "http://127.0.0.1:8080/mcp?api_key=%s"\n' "$(cat state/mcp-reader.key)" |
    curl -fsS --config - \
      -H 'Content-Type: application/json' \
      -H 'Accept: application/json, text/event-stream' \
      --data '{"jsonrpc":"2.0","id":1,"method":"tools/list"}'
```

Create separate keys for clients that need different permissions.

| Permission | MCP tools |
| --- | --- |
| `device.read` | Read coordinator status, device inventory, readings, and traces. |
| `device.write` | Open or close commissioning and enable or disable device tracing. |
| `config.read` | Read non-secret daemon configuration. |
| `config.write` | Change device metadata, MQTT mappings, and default state retention. |

If you expose MCP through a reverse proxy, keep query strings out of its access
logs because they contain the API key. See [MCP configuration](docs/CONFIGURATION.md#mcp-credentials).

## MQTT

To enable MQTT, add an `mqtt` object at the top level of the daemon
configuration. Set `host` and `port` to your broker.

```json
{
  "mqtt": {
    "host": "127.0.0.1",
    "port": 1883,
    "base_topic": "zigharbor",
    "retain_state": true
  }
}
```

The default device topic is its hexadecimal IEEE address. Change it in
the device details if you want a name such as `entry/front-door`.

| Topic | Contents |
| --- | --- |
| `{base_topic}/{device_topic}/state` | Latest reading, timestamp, and battery information when reported. Retention is configurable. |
| `{base_topic}/{device_topic}/event` | Live device changes. |
| `{base_topic}/{device_topic}/low-battery` | Live low-battery warning for one device. |
| `{base_topic}/_daemon/low-battery` | The same warning payload from every accepted device, including its IEEE address. |
| `{base_topic}/_daemon/availability` | Daemon availability, with an MQTT last will. |

## Development

```sh
gmake test
gmake test-browser
gmake test-sanitizers
gmake test-eva
gmake test-wp
```

The integration tests use curl and the Mosquitto broker and client tools.
The browser test requires Python 3, Chromium or Chrome, and ChromeDriver.
The sanitizer target runs ASan and UBSan in separate build directories.
The Frama-C targets run Eva on the MT framing and transport harness and
check selected ACSL contracts with WP. The default WP provers are Alt-Ergo
and Z3, configured in Why3.

* [Configuration](docs/CONFIGURATION.md)
* [Design](docs/DESIGN.md)
* [Implementation plan](docs/IMPLEMENTATION.md)
* [C module diagram](docs/modules.svg)
