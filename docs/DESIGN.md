# ZigHarbor design

Initial design baseline. The proposed host is a Zigbee coordinator application written in ANSI C99. It manages a local Zigbee network through a CC2652P radio, exposes devices through MQTT, REST and HTTP MCP, and serves its own browser UI. The USB module is currently unavailable. The design below is based on documentation and upstream firmware listings. The selected adapter is the SONOFF Zigbee 3.0 USB Dongle Plus (ZBDongle-P). Its physical revision, installed firmware, serial traffic, RF behavior, and device compatibility await hardware verification.

## 1. Host and radio

Use **TI Z-Stack 3.x ZNP coordinator firmware** as the first target. Z-Stack on the CC2652P handles the Zigbee network, routing, and security. The host owns commissioning policy, device discovery, Zigbee Cluster Library (ZCL) behavior for the supported devices, storage, and integration. The CP2102(N) bridge presents a serial port through the OS USB-to-UART driver. The host uses the TI Monitor and Test (MT) protocol over that port. [TI ZNP interface](https://dev.ti.com/tirex/explore/content/simplelink_cc13xx_cc26xx_sdk_5_40_00_40/docs/zigbee/html/zigbee/znp_interface.html) · [TI MT interface](https://dev.ti.com/tirex/explore/content/simplelink_cc13xx_cc26xx_sdk_5_40_00_40/docs/zigbee/html/zigbee/mt_interface.html) · [Silicon Labs CP2102N datasheet](https://www.silabs.com/documents/public/data-sheets/cp2102n-datasheet.pdf)

SONOFF documents a CC2652P, a CP2102(N) serial bridge, and factory Z-Stack 3.x coordinator firmware for the ZBDongle-P. The upstream board matrix lists the `CC1352P2_CC2652P_launchpad_*.zip` coordinator image family and maps CTS/RTS to the board’s DIP switch. Confirm the switch setting and the installed image before enabling hardware flow control. Propose 115200 baud, 8N1 and hardware flow control off as initial settings to verify. Configure baud rate, data bits, parity, stop bits, flow control, and one of two serial selectors in daemon JSON. Probe the installed firmware before choosing whether to flash. Pin and record any selected image and its SHA-256. Firmware flashing is a commissioning or maintenance action. [SONOFF ZBDongle-P](https://sonoff.tech/products/sonoff-zigbee-3-0-usb-dongle-plus-zbdongle-p) [TI CC2652P porting guide](https://dev.ti.com/tirex/content/simplelink_cc13xx_cc26xx_sdk_8_32_00_07/docs/zigbee/html/cc13xx_cc26xx/software-on-cc2652p.html) · [Upstream board-to-firmware table](https://github.com/Koenkk/Z-Stack-firmware/blob/master/coordinator/Z-Stack_3.x.0/README.md)

- **Device node.** Reopen the configured path after detach. This is path-only selection. Use an OS-stable path when tty numbering can change.
- **USB serial number.** Resolve the configured USB bridge serial to its current tty on startup and after detach, optionally also checking the configured VID/PID. On FreeBSD, use a serial-matching `devd` integration to map the USB event to its tty. On Linux, resolve through udev serial aliases or sysfs. Retry if the tty has yet to appear. Missing or duplicate serial matches leave the radio unavailable with a diagnostic. In either mode, verify the expected Zigbee coordinator and network once the port opens. [FreeBSD devd.conf(5)](https://cgit.freebsd.org/src/tree/sbin/devd/devd.conf.5) · [Linux udev serial rules](https://github.com/systemd/systemd/blob/main/rules.d/60-serial.rules)

Use an incremental MT frame decoder with length and checksum validation. Serialize synchronous requests and dispatch asynchronous notifications independently. After a response timeout, recover the transport before issuing a request that could consume a late response. Keep MT replies, radio send confirmations, ZCL responses, and device state reports as distinct outcomes. On unplug/reset, mark radio-derived status unavailable, settle ambiguous commands without replay, and keep retrying with bounded backoff until the radio is available. Reevaluate the configured selector on each reconnect attempt so USB serial mode can recover from tty renumbering. Reapply UART settings, verify radio and network identity, restore endpoint registration and close permit-join before resuming commissioning or actuation. Keep HTTP and the available parts of MQTT running while the serial link is down.

On startup, read identity, firmware version, and network information before permitting operations. Form a fresh test network and later a separate fresh deployment network using distinct state directories. Resume a recognized network after normal restart or power loss. Require an explicit action to form a new one and stop commissioning on a network mismatch or uncertain radio state. Forming, clearing, or restoring a network must never be an implicit consequence of a missing host file or a reconnect.

## 2. Host architecture and dependencies

- **Portable core.** ISO C99 for protocol codecs, device profiles, configuration schema, and command/state logic. Decode wire data explicitly with fixed-width integers and checked lengths. Keep byte order, timeouts, and I/O independent of the platform.
- **POSIX backend.** FreeBSD and Linux are first-class targets. A thin layer handles termios, file descriptors, polling, sockets, monotonic clocks, and durable file operations. A non-POSIX port can supply a new backend.
- **One coordinator process.** One event loop owns the serial port, application state and command dispatch. The MQTT and HTTP adapters manage their own I/O through their library interfaces. If an adapter uses a worker thread, it passes application work to the owning loop through a bounded queue. Bound buffers, connections, pending commands, and per-iteration work. Schedule disk checkpoints outside the frame handling path with a bounded frequency. Measure synchronous disk latency before choosing whether to move persistence off the loop.
- **Shared service layer.** MQTT, REST, the web UI, and HTTP MCP feed the same validation, command dispatch, and state model. A device profile handles its interview, reporting setup, inbound ZCL, and supported writes. Neither transport has its own device rules.
- **Dependency approval.** Start from the system C compiler, libc/POSIX interfaces, and GNU Make. External source copied into the tree counts as a dependency, as do optional libraries and developer tools. Ask for explicit approval before adopting any of them. Record the role, pinned version, license, and transitive dependencies. The MQTT broker and optional reverse proxy are operator-supplied services. Firmware choice and any flashing tools also require explicit agreement. OpenSSL is approved if needed, for example for authenticated MQTT TLS. Keep it optional if the deployment uses plain LAN MQTT and proxy TLS. zerbi is a candidate for an optional authentication build, pending API and dependency review.

### JSON, MQTT and HTTP libraries

**JSON.** Vendor the core cJSON implementation (`cJSON.c`, `cJSON.h`, and the MIT license) from a pinned, reviewed upstream release. Record the version, source commit, and hashes alongside the vendored code. Compile `cJSON.c` directly using the project's GNU Make build. cJSON supplies parsing and serialization. A ZigHarbor JSON layer enforces an input-size limit, a low compile-time nesting limit, whole-document parsing, case-sensitive unique keys, valid UTF-8, and schema-specific type and range checks. Keep wide identifiers such as IEEE addresses in strings. [cJSON upstream documentation and license](https://github.com/DaveGamble/cJSON#readme)

**MQTT.** Use the approved `libmosquitto` client library for MQTT 3.1.1. ZigHarbor needs the client library. Debian stable packages it separately with libc and OpenSSL. FreeBSD's standard port ships a wider Mosquitto package with additional dependencies. Check actual client linkage and the package closure on the intended systems before choosing the packaging approach. Obtain separate approval for package installation and any additional dependencies. If the standard FreeBSD package is too broad, evaluate a client-only build and its build-time dependencies for approval. Keep network connect and DNS work from blocking the serial loop. The documented asynchronous connect API uses a library-managed thread. If used, keep state ownership with the daemon loop and hand off callbacks through a bounded queue. [libmosquitto C API](https://mosquitto.org/api/files/mosquitto-h.html) · [Debian client package](https://packages.debian.org/stable/libs/libmosquitto1) · [FreeBSD port](https://www.freshports.org/net/mosquitto/)

**HTTP.** Use the approved GNU libmicrohttpd as the first HTTP server backend. Keep the backend replaceable at build time so an in-tree server can implement the same contract later. Qualify TCP and Unix sockets, listener replacement on reload, request limits, HTTP behind the chosen proxy and the MCP exchange. Check the selected package's linkage and licensing on both target platforms. [GNU libmicrohttpd manual](https://www.gnu.org/software/libmicrohttpd/manual/libmicrohttpd.pdf)

## 3. Configuration and local state

Use a versioned JSON configuration for serial settings, data directory, network creation policy, MQTT connection and daemon-wide `mqtt.base_topic`, HTTP listener and authentication mode. Validate before starting. On SIGHUP the handler wakes the event loop, which reloads only the daemon configuration JSON. Parse and validate a candidate snapshot before applying it. Reject invalid candidates with a diagnostic and preserve the active configuration. Stage new listeners before retiring old ones when possible. A valid serial or broker change triggers a controlled reconnect and reports progress. Changes that would switch data directory or alter an already formed network are rejected on reload and use the explicit maintenance or commissioning path. Node files and network state are excluded from SIGHUP. Allow operator-managed labels, physical locations, and device MQTT prefixes through the UI and API. Reject duplicate keys, invalid topic mappings, unsupported versions, and invalid combinations of listener and authentication settings.

```text
orchestrator.json
state/
  network.json
  nodes/
    00124b0012345678.json
    00124b0087654321.json
  backups/
```

Name each node file for its canonical 64-bit IEEE address, written as 16 lowercase hex digits. Treat the network short address as a mutable routing hint. A node contains schema version, label, physical location (e.g. `Workshop / north door`), identity, endpoints and clusters, detected profile, interview status, the device MQTT prefix (`mqtt.device_topic`) and retention settings, last observations with timestamps and quality, and timestamps for commissioning and last contact. Publish API snapshots from the in-memory registry. Permit manual node-file edits with the daemon stopped and validate on load. Preserve unsupported or invalid files and surface the error.

Use a single writer. Write a temporary file in the same directory, flush and sync it, rename it over the previous version, then sync the directory. Test durability on each supported OS. Persist configuration and commissioning changes promptly and coalesce frequent sensor updates. Keep the last reading across restart with its original timestamp and a freshness indicator. Keep a removal record so that a late device announce cannot silently reinstate an operator-removed mapping.

Keep host network metadata and radio recovery material separate. An inventory can restore labels and mappings. Coordinator replacement additionally needs a firmware-compatible way to preserve or restore network identity and security state. Qualify this on a spare radio before promising migration without re-pairing. Store any recovery material and credentials in permission-restricted files and keep them out of HTTP responses, MQTT, and logs.

## 4. Commissioning and device profiles

Run the daemon across transient serial, broker, DNS, network, proxy-client and storage faults. Retry disconnected subsystems independently with bounded backoff and jitter while serving available functions. Reconnect and re-subscribe MQTT, rediscover the USB serial path, and retry dirty state checkpoints after storage is writable. Surface degraded state and the last error. Pause affected operations if durable state or radio identity cannot be verified and resume them automatically once the same valid inputs return. A fault never implicitly forms a network, changes an actuator state, or discards node files. Explicit new-network provisioning is an operator action.

Start with joining closed. An authorized operator can open the same 60-second permit-join window from the web UI, REST, MCP or the CLI client. The CLI uses the REST operation over a configured TCP or Unix socket. Expose status and early close through all four entry points. Install codes are optional on the deployment network. Add install-code commissioning when the selected firmware and devices have been qualified for it. Show the hardware-confirmed deadline when available and close early on request. After a daemon or serial recovery, explicitly close joining on the radio once reachable and show that the state is unknown until it responds.

On announcement, resolve IEEE identity, discover endpoints and descriptors, read manufacturer/model where available, select a profile, configure enrollment/binding/reporting as required, then expose the device's capabilities. Use resumable interview stages and bounded retries across wakeups. A device can be on the Zigbee network while its interview or application approval is pending. Unknown devices appear for inspection with no writable capabilities. Use observed endpoints, cluster direction, model and manufacturer to match profiles. Keep exceptions tied to models and recorded frames.

| Device class | Proposed support |
| --- | --- |
| Door/window contact | IAS Zone contact profile. Support CIE registration and enrollment where required. Keep open/closed distinct from low battery and tamper. |
| Motion | IAS Zone motion or Occupancy Sensing according to the device. Expose actual device reports. Add a model-specific clear timer only when needed and identify inferred clears. |
| Temperature and humidity | Standard measurement clusters. Validate sentinel values and expose °C and % RH. |
| Illuminance | Illuminance Measurement. Convert Zigbee's encoded measurement to lux and handle invalid and below-range readings. |
| Light bulbs | Candidate early actuator profile after sensor qualification. Start with standard On/Off and add level or color only where a selected model supports it. |
| Heating thermostat and TRV | Standard Thermostat capabilities where present, including measured temperature, heating setpoint, mode, and demand when reported. Implement manufacturer-specific mappings only for selected models. Let the device run its own control loop. |
| Valve actuator | Choose a profile from the actual product, such as a thermostat/TRV, binary valve or proportional valve. Expose supported commands and report position only when observable. A successful send alone cannot verify movement. |

A standards-based cluster is a starting point for each profile. Qualify concrete manufacturer/model pairs, including battery state, wake timing, enrollment order and any proprietary attributes. [Zigbee Cluster Library specification](https://etc.athom.com/zigbee_cluster_specification.pdf) · [NXP Zigbee 3.0 cluster library guide](https://mcuxpresso.nxp.com/mcuxsdk/25.03.00/html/_static/wireless/Zigbee/JN-UG-3132-ZigBee3-Cluster-Library.pdf)

## 5. MQTT and actuation

Propose MQTT 3.1.1 with a clean session, reconnect backoff, re-subscription, QoS 1 for state and commands, and an availability topic with a last will. Use a configured broker. Every device topic has the form `{base_topic}/{device_topic}/{device_specific_subtopic}`. The daemon configuration defaults `mqtt.base_topic` to `zigharbor`. On discovery initialize `mqtt.device_topic` in the node file to its 16-digit lowercase hexadecimal IEEE address without a `0x` prefix. The operator can edit the device prefix independently of its identity, filename and physical location. Permit a relative prefix with multiple MQTT levels, such as `ground-floor/front-door`. Reserve daemon availability at `{base_topic}/_daemon/availability`. Reject wildcards, empty topic levels and conflicts with existing device namespaces or reserved daemon topics on configuration reload and node changes.

A contact sensor could publish `zigharbor/00124b0012345678/state` by default, or `zigharbor/ground-floor/front-door/state` after an operator changes its device prefix. Propose standard suffixes `state` and `event` for telemetry, and `set` and `result` for actuators. Allow profile-defined endpoint subpaths where a multi-endpoint device needs them.

Make retention of timestamped state reports configurable per device or capability with a daemon default, proposed off. Publish transitions as live events and keep results non-retained. When changing a previously retained mapping, clear its obsolete retained snapshot before retiring the old topic, with retry on broker failure. On broker reconnect, republish only the latest timestamped state snapshot for each configured mapping, with its original observation time and current freshness. Transient events are live-only and are dropped while disconnected. Keep the offline state backlog coalesced by mapping so the MQTT client does not replay intermediate snapshots or offline events.

Use absolute set commands, a caller-supplied request ID, and a short expiry. Deduplicate IDs for the lifetime of the daemon within a bounded window. Configure publishers to send commands without retention and reject retained delivery when the flag is visible. MQTT 3.1.1 clears the flag for publications matching an established subscription, so freshness and idempotent semantics still matter. Broker ACLs should restrict command publication to designated actors. [OASIS MQTT 3.1.1 §§3.1, 3.3 and 4.3](https://docs.oasis-open.org/mqtt/mqtt/v3.1.1/mqtt-v3.1.1.html)

REST and MQTT return the same command outcome model. Acceptance means locally queued. Subsequent outcomes identify transmission or a matching device response and report observed state separately. Validate capability, unit, range, and operation support before sending. Propose no replay across restart or reconnect. For sleepy actuators, either reject when delivery is unavailable or use an explicitly enabled, short-lived wake queue per profile. No setpoint or valve position is implicitly reasserted from persisted state.

## 6. REST, web UI, CLI and HTTP MCP

Use one HTTP application with two listener types, TCP and Unix-domain stream sockets. Start with a restricted Unix socket or an explicitly configured bind on the restricted wired LAN. Direct unauthenticated TCP is available for the restricted wired network through an explicit bind address. With a reverse proxy, prefer a Unix socket in a restricted directory, owned by the daemon and accessible to the proxy group. The proxy handles TLS and any configured access control. Ignore forwarded identity headers by default. Scope any trusted proxy metadata to the dedicated listener. Use one same-origin UI and API, validate Host and browser origin on writes, and require JSON with a CSRF defense for browser mutations, including when application authentication is disabled.

Proposed modes are `none`, `basic`, and `zerbi`. Basic can be enforced at the TLS-terminating proxy or offered as an application mode after deciding credential verification and storage. Use TLS on the client-facing leg for Basic. For zerbi, confirm the library API and whether browser login and REST clients need distinct flows against `auth.tspi.at`. Keep credentials separate from node files. [RFC 7617](https://www.rfc-editor.org/rfc/rfc7617.html)

Keep libmicrohttpd types and callbacks private to its adapter. The adapter owns listener lifecycle, connection handling, HTTP framing, deadlines and size limits. It passes a ZigHarbor request with method, path, query, headers, body and listener identity to the shared HTTP application. The application owns routing, authentication, browser request checks, REST, MCP and UI asset selection. It returns a ZigHarbor response with status, headers and body. Define ownership and lifetime of request and response data at that boundary. Apply the same HTTP contract checks to every backend, including both listener types, reverse-proxy behavior, malformed framing, request limits, authentication, and MCP request/response semantics. [RFC 9112](https://www.rfc-editor.org/rfc/rfc9112.html)

| Proposed API | Purpose |
| --- | --- |
| `GET /api/v1/status` | Radio and broker connection, firmware version, network identity/channel, commissioning state, health and counts. |
| `GET /api/v1/nodes`, `GET /api/v1/nodes/{ieee}` | Inventory, profile and endpoint details, last values and timestamps. |
| `PATCH /api/v1/nodes/{ieee}` | Change operator label, physical location and device MQTT prefixes. |
| `PUT /api/v1/nodes/{ieee}/trace`, `DELETE /api/v1/nodes/{ieee}/trace` | Enable or disable runtime message tracing for one node. |
| `POST /api/v1/join-window`, `DELETE /api/v1/join-window` | Open or close provisioning. |
| `POST /api/v1/nodes/{ieee}/commands`, `GET /api/v1/commands/{id}` | Submit a capability command and read its progress. |

Serve `/mcp?api_key=<key>` using MCP Streamable HTTP. Enable it independently of browser/REST authentication. Configure multiple named keys with an explicit permission set for each. Check the key and permission on every tool call, including calls made after a configuration reload. Keep key material out of request logs, traces and redirects, including proxy logs. Keep key and permission administration local to the daemon configuration so a configuration-write key cannot grant itself access.

| MCP permission | Proposed scope |
| --- | --- |
| `config.read` | Read non-secret daemon settings and configuration metadata. |
| `config.write` | Change supported daemon or per-node settings such as device location and MQTT mapping. |
| `device.read` | Read inventory, last state, availability and device diagnostics. |
| `device.write` | Open or close provisioning, change runtime device controls such as tracing, and send supported actuator commands. |

Read and write grants can be combined independently. Tools that both read and mutate require both applicable grants or return only the allowed result. Propose explicit key permissions in the daemon configuration with secrets referenced from private files. Settle the initial supported MCP revisions against the actual agents, with a compatibility test for the existing query-key URL pattern. [MCP Streamable HTTP 2026-07-28](https://modelcontextprotocol.org/specification/2026-07-28/basic/transports/streamable-http) · [MCP transports 2025-11-25](https://modelcontextprotocol.io/specification/2025-11-25/basic/transports)

Enable and disable tracing per node at runtime from the device panel, REST or an authorized MCP tool. Trace all inbound and outbound application messages the host can attribute to that node, including raw payloads, decoded data, direction, timestamp, endpoint and cluster. Use the currently resolved IEEE address for attribution. Keep tracing off initially and store traces in a bounded local buffer with a dropped-entry count. Treat it as host-side message tracing. Frames handled only by the radio require a separate RF capture.

Serve local HTML, CSS and JavaScript with no build-time frontend toolchain or CDN. Use a compact overview panel for radio/network/broker health, a device list searchable by name and location, details organized by capability, and a commissioning panel with a countdown and interview progress. Show reading ages alongside values and distinguish unknown, stale, and current data. Actuator controls show requested and observed values and the progress of the last command. Start with modest polling against the REST API. Add a push transport when latency or client load warrants it.

## 7. Router option

**A second ZBDongle-P will serve as the Zigbee router** with matching standalone firmware and continuous power. [SONOFF supported firmware](https://dongle.sonoff.tech/guide/zbdongle-p/supported_firmware/) Join it to the coordinator's network, then verify actual forwarding and rejoin after a power cycle. Routing runs on the radio. A separate daemon is useful if we identify host-side requirements such as remote diagnostics, provisioning or monitoring and verify that the chosen firmware offers a management interface. TI documents logical-role selection in its generic ZNP commissioning flow. Qualify that flow against the exact image before considering a host-managed ZNP router. [Koenkk firmware repository](https://github.com/Koenkk/Z-Stack-firmware) · [Router firmware and joining documentation](https://github.com/Koenkk/zigbee2mqtt.io/blob/master/docs/devices/ti.router.md) · [TI ZNP commissioning flow](https://dev.ti.com/tirex/explore/content/simplelink_cc13xx_cc26xx_sdk_5_40_00_40/docs/zigbee/html/zigbee/znp_interface.html)

## 8. Suggested build sequence after design review

See the [implementation plan](IMPLEMENTATION.md) for milestones, exit checks and decisions needed at each stage.

1. **Hardware-free development.** Build a deterministic simulated radio transport and C fixtures for MT framing, request timeouts, asynchronous reordering, disconnect/reconnect, commissioning state, and the first sensor reports. Exercise daemon-only SIGHUP reload and invalid-config rollback, JSON state recovery, device renumbering, MQTT disconnect and command freshness, REST and MCP over both socket types, per-key access enforcement, CLI commissioning, and per-node trace controls. Run the host checks on FreeBSD and Linux. Label simulated records in UI and fixtures.
2. **Radio bring-up.** Identify the actual adapter, confirm stable serial identity and the approved firmware, probe version and network state on a test network, then verify join-window expiry, replug by device node and USB serial, restart and network preservation.
3. **First device slice.** Qualify one contact and one motion sensor once the exact models are selected, likely SONOFF or a similar vendor. Exercise enrollment, reporting, JSON restart recovery, MQTT and the browser. Capture sanitized traces for regression tests. Verify each device's asleep and rejoin behavior.
4. **More sensors and actuation.** Qualify illuminance next. Then consider a light bulb as the first actuator, plus temperature and humidity sensors as models are selected. Add heating and valve control after the initial sensor profiles are tested. Qualify command status against readback or reports, including stale data, duplicate commands, expiry and device unavailability. Test any claimed physical valve behavior on the device.
5. **Optional integrations.** Qualify the standalone router and test network recovery with a spare. Qualify authentication adapters where required.

## 9. Decisions during implementation

The Vellumor Workspace project hierarchy is **Wireless → Zigbee → Orchestrator → ZigHarbor**.

| Decision | Suggested starting point |
| --- | --- |
| What deployment scale should we test? | Qualify FreeBSD and Linux. Start with one coordinator, one LAN and a modest number of devices. Set measurable limits once the intended node count is known. |
| Which firmware build and flash method? | Probe the ZBDongle-P factory image first. If a replacement is needed, pin a board-specific Z-Stack 3.x coordinator image and agree on the flashing tool. |
| Which radio channels and recovery requirements? | Use separate fresh test and deployment networks. Choose channels after surveying local 2.4 GHz usage. Qualify spare-radio recovery before depending on it. |
| When should optional install codes be added? | Ship the 60-second operator window first. Qualify an install-code commissioning flow against selected firmware and a compatible device when there is a deployment need. |
| Which device models should drive support? | Choose one contact and one motion sensor by exact model first. Select an illuminance sensor next, then consider a light bulb before heating and valves. Add proprietary models against captured traces as needed. |
| How should node files be edited and how much history is needed? | One file per IEEE address, manual edits while stopped, API changes while running. Keep latest timestamped state locally. Let an external MQTT consumer collect history if needed. |
| Which MQTT broker conventions are required? | Use MQTT 3.1.1 and JSON under the configured daemon and device prefixes. Decide whether existing automations require a fixed payload format, discovery conventions or broker TLS. |
| Where should HTTP authentication live? | Use `none` on a deliberately bound wired LAN or a restricted Unix socket. Use proxy Basic or the approved zerbi integration for remote access. Decide whether daemon-native Basic is required and whether API automation needs its own credential mode. |
| Which package builds and cJSON release should we pin? | Check the package closure for libmosquitto and libmicrohttpd on FreeBSD and Linux. Review the cJSON release and vendor its core and license. |
| Who controls heating and what happens on loss of contact? | Give the thermostat its local control loop. Expose only qualified setpoints or modes initially. For each valve or TRV, agree on limits, confirmation, and offline behavior before enabling writes. |
| Which MCP clients and keys do we qualify first? | Test initialize, tool listing, and tool calls with the intended agents through the query-key route. Verify read-only, configuration-write and device-write key combinations. |

## Investigation record

Downloaded copies of the reference documents are stored locally in `docs/external/`, excluded by Git. The local index records source URLs and the SHA-256 manifest identifies the downloaded files.

The Workspace hierarchy is Wireless → Zigbee → Orchestrator → ZigHarbor. The initial visible searches yielded no adapter-specific prior work. The project hub and its adapter, bridge, ZNP and router notes record documented findings. Board inspection, actual firmware identification, UART capture and RF measurements are pending.

| Vellumor note | Entity UUID |
| --- | --- |
| Wireless | `fa13b726-f512-4b33-a2af-33c6bc492a75` |
| Zigbee | `98247182-2f8b-4d99-bb9c-6052be163e56` |
| Orchestrator | `8633f9a4-374f-4da0-a83b-ce4bd560d1e3` |
| ZigHarbor | `15a0cd63-f4aa-4a04-9eb9-57d1bc167d7b` |
| SONOFF ZBDongle-P | `d0438857-1e83-4af0-98a4-e92a8cf59db1` |
| CP2102(N) serial bridge | `c0997141-1eb1-4ebc-98aa-3ec37255bfc7` |
| TI Z-Stack ZNP and MT UART | `eb6b4848-1a28-4b56-a2bd-f5cbe3d344d7` |
| Standalone ZBDongle-P router firmware | `9e1ea90e-47ff-4a45-9907-5bbe9d84707b` |
