# ZigHarbor configuration

Run the development fixture with `build/zigharbord -c examples/development.json`.
The example uses a deterministic ZNP simulator and localhost HTTP.
See [README](../README.md) for build and CLI commands.

## Daemon JSON, version 1

The root requires `version: 1`, a `serial` object, and an `http` object.
Omitting MQTT or leaving `mqtt.host` empty disables the broker connection.

| Object | Fields |
| --- | --- |
| Root | `state_dir` defaults to `state`. `web_dir` defaults to the installed dashboard directory under `PREFIX/share/zigharbor/web`. |
| `serial` | `mode` is `simulated` or `serial`. In serial mode specify either an absolute `path` or a `usb_serial`. UART defaults are `baud: 115200`, `data_bits: 8`, `stop_bits: 1`, `parity: "none"`, and `flow_control: false`. In simulation, `simulation_period_ms` controls fixture reports. |
| `mqtt` | Set `host`, optional `port` (1883), `client_id`, `base_topic` (`zigharbor`), and `retain_state` (false). Optional `username` and `password_file` configure broker authentication. Set `cafile` for TLS with a trusted CA. |
| `http` | `address` and `port` default to `127.0.0.1:8080`. Set `port: 0` for Unix-only service. `unix_socket` is an absolute path, and `socket_mode` is a decimal permission mask (432 means octal 0660). `allowed_host` adds an explicit Host for proxy access. The initial local authentication mode is `"none"`. |
| `http.mcp` | Set `enabled: true` and add a `keys` array. Each entry holds a `name`, private key `file`, and `permissions` array. |

For a permission-restricted Unix socket, put the socket in a directory with
restricted traversal and write access. Use `zigharborctl -s <socket>` locally.
On Linux, USB-serial selection enumerates tty devices through sysfs. On
FreeBSD it matches the USB serial and tty name reported for the CP210x
(`uslcom`) driver, with a fallback to
`serial_alias_dir/<usb_serial>` for an operator-managed path such as a
`devd`-maintained symlink. The alias directory defaults to
`/dev/zigharbor/by-serial`.

The daemon applies a valid JSON configuration on SIGHUP. It preserves the
active configuration on validation or listener errors. Changing the data
directory or switching between simulation and physical radio requires a
restart. Node inventory and network state are independent of SIGHUP.

### MCP credentials

Use one key value per file with permissions such as 0600. The value is a
URL-safe token. A read-only agent might get `["device.read"]`; a commissioning
agent can get `["device.write"]`. Configuration scopes are `config.read` and
`config.write`. Configuration write can change node metadata and the daemon's
default MQTT state retention. Keep key management in the local configuration.
MCP uses the `/mcp?api_key=<key>` route over Streamable HTTP. Initial protocol
negotiation supports revisions 2025-03-26, 2025-06-18 and 2025-11-25.

## Coordinator startup

Keep simulator state and physical coordinator state in separate directories.
In serial mode, the default is to resume the identity already saved in
`network.json`. ZigHarbor checks the coordinator's IEEE address and extended
PAN ID before enabling the join window. It can request Z-Stack
initialization-only on an idle adapter and wait for its saved network to
return. An active but unfamiliar network, inconsistent state, or an endpoint
owned by an incompatible profile appears as an error in the dashboard.

Open **Coordinator and configuration** in the dashboard for the following
actions, or use `POST /api/v1/coordinator` with JSON. `GET` on the same path
reports coordinator state, firmware, IEEE address, PAN ID and channel.

| Action | JSON fields and confirmation |
| --- | --- |
| Resume | `{"mode":"resume","confirm":"RESUME"}` reopens the transport and rechecks the saved identity. |
| Adopt | `mode: "adopt"`, `coordinator` and `extended_pan` as 16 lowercase hex digits, and `confirm: "ADOPT <coordinator>"` with the actual address. This records a matching network already on the radio. Use an empty local inventory. |
| Form | `mode: "form"`, the two identifiers above, `pan_id` from 1 to 65534 (decimal), `channel` from 11 to 26, and `confirm: "FORM <coordinator>"`. This requires a blank coordinator in coordinator role, an empty inventory and an unset firmware startup-reset option. |

For a headless physical setup, place the same policy fields under
`serial.network` using `mode: "known"`, `"adopt"`, or `"form"` without the
confirmation field. Select the radio with an absolute `serial.path` or
`serial.usb_serial`. Use the IEEE address from the probe result, rather than
the USB serial, for `coordinator`. Forming a network sets the selected channel,
PAN identifiers and a fresh OS-generated network key before requesting BDB
formation. It records the intended identity before issuing formation, so a
restart can recognize a completed formation without issuing it again. A
pending attempt with an unresolved result remains visible as a diagnostic.
After the identity is recorded, reconnects do identity checks and reuse it.

## Device approval and removal

Open the commissioning window to let new devices join Zigbee. ZigHarbor
interviews them and shows them under **Pending devices**. Select **Accept**
to add a device to the managed inventory and publish its latest state.
MQTT state and events are held while a device is pending. Device records
created before this feature are treated as accepted.

Select **Reject** on a pending device or **Remove device** in an accepted
device's details. After confirmation, ZigHarbor blocks the IEEE address and
requests that the device leave without rejoining. Removal also queues cleanup
of its retained MQTT state. The dashboard keeps the record under **Rejected
and removed devices** and shows **Leave pending** until ZigHarbor receives
a successful leave response or a matching leave indication. An offline
device may need to announce itself again before ZigHarbor can retry.
Rejected or removed devices stay blocked after daemon restart and if they
announce during a later commissioning window.

To recommission the same device, choose **Allow pairing again**, open the
commissioning window, and put the device into pairing mode. It returns to
**Pending devices** for a fresh interview and approval. ZigHarbor preserves
its label, location, and MQTT topic and waits for fresh readings.

The REST action is `POST /api/v1/nodes/{ieee}/admission` with
`{"action":"accept"}`, `{"action":"reject","confirm":"REJECT"}`, or
`{"action":"remove","confirm":"REMOVE"}`, or `{"action":"pair_again"}`.
The node response includes
`admission` and `leave`. HTTP 409 means the current admission status does
not allow the requested transition.

## Battery reports and MQTT warnings

The dashboard and MQTT state show battery percentage and voltage when the
device reports those Power Configuration attributes. The state payload uses
`battery_percent`, `battery_voltage_v`, and `battery_observed_ms`. The
`low_battery` flag reflects either an IAS Zone low-battery flag or an active
reported Power Configuration battery alarm.

When an accepted device enters a low-battery state, ZigHarbor publishes the
same JSON warning to `{base_topic}/{device_topic}/low-battery` and
`{base_topic}/_daemon/low-battery`. The payload includes the device IEEE
address, device topic, event timestamp, and available readings. Warnings are
live-only and non-retained. The latest alarm flag remains in device state.

## Portable configuration backup and restore

The dashboard downloads JSON from `GET /api/v1/backup` and uploads it through
`POST /api/v1/restore` as `{"confirm":"RESTORE", "bundle":{...}}`, where
`bundle` is the downloaded object. End commissioning before restoring.
The daemon queues the accepted restore as a durable journal, applies it, and
retries pending work after a daemon restart. Check `restore_pending` and
`restore_error` in `GET /api/v1/status`.

The bundle carries saved network identity, MQTT base topic and default
retention, and device records. Restore merges into the matching network,
retaining newer observations for existing devices and importing saved
observations for newly restored records. It rejects conflicting identities,
conflicting topic paths, and an existing device registry whose network
identity is missing. When the base topic changes, the daemon clears the
old retained device states on the configured broker and republishes them
under the restored base topic. Broker credentials, listener and USB device settings, MCP
key material, and coordinator firmware or NV keys remain local. The bundle
can restore ZigHarbor's host-side configuration for the same network. A
replacement Zigbee radio requires its own compatible network and key backup.

Coordinator actions and backup/restore require a loopback connection or
a Unix socket. A reverse proxy can expose them through either local transport.
Apply the proxy's operator authentication before exposing these routes.

## Persistent node JSON, version 1

Each node is stored as `state_dir/nodes/<ieee>.json` with its 16 lowercase hex
IEEE digits. Operator fields are `label`, `location`, `device_topic`, and
`retain_state`. Retention values are -1 for the daemon default, 0 to disable,
and 1 to enable. The initial `device_topic` is the IEEE address. Relative
subpaths are supported.

The file also stores the selected profile, endpoint and cluster, the
simulation marker, last observed state, battery/tamper flags, and
`observed_ms` and `last_seen_ms` in UTC epoch milliseconds. The active radio
interview, current short address, and trace buffer are runtime state. Change
metadata using REST, the dashboard, or a scoped MCP key while the daemon is
running. For manual edits, stop the daemon before editing the file.
