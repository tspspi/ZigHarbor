# ZigHarbor implementation plan

The first hardware milestone is one contact sensor and one motion sensor on a fresh SONOFF ZBDongle-P test network. An operator can commission both devices from the web UI, REST, MCP, or CLI. Their reports reach the dashboard and MQTT, their inventory and last observed state survive a restart, and the coordinator recovers automatically after USB detach and reattach. Build and exercise the host-side path on FreeBSD and Linux. [Design and open decisions](DESIGN.md)

## Baseline and build workflow

Commit the agreed design and this plan as `Finished design` before source implementation or builds begin. Use a root `Makefile` for the daemon, CLI, and test fixtures. Invoke GNU Make as `gmake` on FreeBSD and as `make` where that is GNU Make on Linux. Honor toolchain flags, `PREFIX`, and `DESTDIR` for package staging.

Provide a FreeBSD overlay port under `ports/net/zigharbor/`. Its BSD Makefile invokes the project build through `USES=gmake`. Include the port description, packaging metadata, staged install manifest, and distfile checksums with the first buildable release. Use `USE_GITHUB` with the actual GitHub owner and repository, and an immutable version tag or commit. Generate `distinfo` from that published source after the push. Verify fetch, checksum, build, and stage from the overlay port. [FreeBSD Porter's Handbook](https://docs.freebsd.org/en/books/porters-handbook/makefiles/)

## 1. Host foundation and simulated radio

- Set up the GNU Make C99 build for the daemon, CLI, and test fixtures. Keep POSIX-specific I/O in the host layer. Give the service loop ownership of state and command dispatch.
- Define the radio transport interface and a deterministic simulated ZNP peer. Implement incremental MT frame parsing, serialized request handling, asynchronous indications, deadlines, and reconnect transitions. Keep device profiles above this interface.
- Define versioned daemon and node JSON schemas. Vendor the reviewed cJSON release with its license and source identity. Add the ZigHarbor validation layer for bounded input, unique case-sensitive keys, UTF-8, numeric ranges and safe serialization.

**Exit check.** The portable core builds on both target platforms and the simulated peer can drive valid frames, fragmented input, malformed frames, late responses, and a disconnect/reconnect without real hardware.

## 2. First complete slice with simulated sensors

- Implement daemon configuration, per-IEEE node files, atomic state saves, timestamped observations, and SIGHUP reload of daemon configuration only. Start with configuration validation and retain the active configuration on a rejected reload.
- Add commissioning and read-only contact/motion profiles. Drive an announcement, interview, enrollment, report, and restart from the simulated peer. Mark simulated observations in diagnostics and the dashboard.
- Add a libmosquitto adapter with MQTT 3.1.1, the daemon and node topic prefixes, an availability last will, configurable state retention, and reconnect publication of the latest timestamped state. Keep transient events live-only.
- Add a libmicrohttpd adapter for TCP and Unix sockets. Put routing, authentication, REST, UI, and MCP in HTTP application code that accepts ZigHarbor request and response types. Add CLI commands for status and opening and closing commissioning through REST.
- Implement four independently grantable MCP permissions per key, including device-write for commissioning. Route join operations from all four entry points into one 60-second commissioning service. Add per-node runtime trace controls and the first dashboard panels.

**Exit check.** On FreeBSD and Linux, simulated contact and motion reports appear in MQTT and the dashboard. Restart preserves node identity, operator metadata, and the observation timestamp. Invalid SIGHUP reload preserves the active configuration. MQTT reconnect republishes current snapshots without replaying transient events. The HTTP contract passes over both listeners, using authorized and unauthorized MCP keys, and all four commissioning entry points see the same deadline and close state.

## 3. ZBDongle-P bring-up

- Record the hardware revision, USB serial identity, UART settings, and factory firmware version. Probe the installed Z-Stack image before selecting a replacement. Establish a fresh test network with its own state directory.
- Exercise both configured selectors. Check the original node path in path-only mode. In USB-serial mode confirm recovery after tty renumbering and test the FreeBSD devd and Linux udev or sysfs integrations. Verify radio and network identity on every reconnect.
- Verify serial loss, broker loss, dongle reset, daemon restart, and join-window expiry. Keep status inspectable during degraded operation. Verify that recovery resumes the established network and restores device handling.

**Exit check.** The daemon can run the test network and resume after detach/reattach without an operator restarting or reconfiguring it. The exact firmware and USB observations are recorded separately from simulation results.

The software startup paths, including explicit formation and adoption, saved
network resume, and re-registration after reattach, are covered by the ZNP
pseudo-terminal fixture. The REST and dashboard maintenance controls expose
startup actions and portable configuration backup and restore. The fixture
exercises protocol behavior without establishing hardware or RF compatibility.
See [configuration](CONFIGURATION.md#coordinator-startup) and the
[C module diagram](modules.svg).


## 4. Qualify contact and motion devices

- Select one exact model of each. Capture representative enrollment and report exchanges and add sanitized regression fixtures. Verify sleeping-device interviews, rejoin, and last-state timestamps.
- Commission from the UI, CLI, REST, and MCP across the two devices. Confirm door open/closed and motion behavior against physical triggers, including the device's reported or inferred clear behavior where relevant. Check the dashboard and MQTT with default and custom device prefixes.
- Confirm that a daemon restart preserves mapped devices, labels, locations, and readings. Verify the timestamp and freshness displayed for each restored observation.

**Exit check.** Both physical sensors meet the first hardware milestone on the test network. Deploy a separately formed production network when the commissioning and recovery checks pass.

## 5. Follow-on device and deployment work

Qualify an illuminance sensor next. Consider a light bulb as the first actuator and add temperature/humidity profiles as models are selected. Delay heating and valve writes until the sensor baseline is qualified and each actuator's operating limits, offline behavior, command expiry, and readback are agreed. Qualify standalone router forwarding and power-cycle recovery on a second dongle. Schedule optional install-code commissioning, proxy Basic or zerbi integration, and spare-radio restore by deployment need. Spare-radio restore qualification is required before promising coordinator replacement without re-pairing.

## Decisions at the point of use

| Decision | Needed by | Proposed approach |
| --- | --- | --- |
| cJSON revision | Configuration and persistence work | Pin a reviewed upstream release, record its source identity and hashes, and compile the vendored core under GNU Make. |
| Build and runtime packages | First integration build using libmosquitto or libmicrohttpd | Check existing system libraries and target dependency chains. Prefer system packages where the closure is acceptable. Ask before any installation, upgrade, or environment change. |
| GitHub source for the FreeBSD overlay port | First packaging check | Fill in the published source coordinates, pin the revision and generate the distfile checksum after push. |
| Test broker and initial MCP clients | Simulated integration acceptance | Use an existing or explicitly approved test broker and the intended query-key MCP client. Keep test topics distinct from any live automation. |
| Exact dongle firmware and sensor models | Physical bring-up and device qualification | Probe the factory image. Pick contact and motion models by exact identifier and verify their actual reports. |
| Channel and production settings | Network formation | Survey local channel usage and keep separate test and production state. Confirm binding address, socket group, MQTT broker, and final key grants for deployment. |
