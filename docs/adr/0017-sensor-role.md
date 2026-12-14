# ADR 0017 — Sensor role: upstream's simple_sensor, upstream-shaped, an endpoint

Status: accepted (2026-12-14); implemented on `dev`, uncommitted at the time of writing

## Context

Upstream MeshCore has a sensor role (`examples/simple_sensor`): a node that answers telemetry, min/max/avg and
access-list requests, pushes telemetry to subscribed clients when a value moves, and sends alert texts to its
admins. Its application logic (which values to record, which alerts to raise) is a compile-time subclass (`MyMesh`
in `main.cpp`); the only one upstream ships is a battery demo. ZephCore had no sensor role.

Three structures were weighed (devdocs/SENSOR_ROLE_PLAN.md): a third copy of the server code; the sensor as a
`RepeaterMesh` subclass, as the forwarder is; a shared `ServerMesh` base under repeater, room server and sensor.
The base class would reverse S7-04 (LLD 07 §12), which rebuilt `RepeaterMesh` and `RoomServerMesh` on upstream's
text so upstream commits port mechanically. A repeater subclass carries the whole forwarding path, so "cannot be
made a repeater by a command" would rest on one override. Each image links one role, so duplicated source costs no
flash in any image.

## Decision

- **D1, upstream-shaped.** `app/SensorMesh.{h,cpp}` is upstream's `SensorMesh` text and order (from `0ec90837`), every
  ZephCore change fenced `// ZEPHCORE:`, as the repeater and room server after S7-04; listed in `.editorconfig` as
  Shared, with `helpers/sensors/TimeSeriesData.*` and `helpers/GPSLocHelper.h`. The application layer is
  `src/main_sensor.cpp`'s `MyMesh`, where upstream has it.
- **D2, an endpoint.** `allowPacketForward()` is false and `set repeat on` answers `ERR - repeat now deprecated`, as
  the room server (upstream did the same to its room server in `8579c667`/`481f72ca`). Upstream's sensor can be
  switched to repeat; ours cannot.
- **D3, improvements outside the role file.** Configuration (alert rules with a clear value, recorded series, the
  read interval) is `helpers/sensors/SensorRules`, pure and host-tested, set over the CLI (`alert`, `series`,
  `sensor.interval`) and kept in `<base>/sensor` (one versioned blob, atomic replace). The defaults are upstream's
  battery demo. `TimeSeriesData` keeps its readings on a time grid with empty (NaN) slots, where upstream zero-fills
  and closes gaps; an empty series is left out of the min/max/avg reply.
- **D4, size.** Optional parts are gated on capability: `ClientInfo::extra.sensor` only in sensor builds, user I/O
  (`io`) only on a board with a `zephcore,user-io` node, the Radiacode only where the board has Bluetooth
  (`sensor.conf` keeps the platform's `CONFIG_BT`). Pool sizes are Kconfig (`ZEPHCORE_SENSOR_*`); no heap.
- **Floods: as upstream, nothing more** (architect). Alerts and subscription pushes keep upstream's routing: direct
  with a known path, else a scoped flood. The periodic flood advert defaults to off, upstream's sensor value
  (`initNodePrefs()` gives 47 h to the other roles). No flood fallback is added.
- **Identity.** USB product "ZephCore Sensor", PID 0x0007; outside its own files the role is repeater-shaped
  (`ZEPHCORE_REPEATER=1`, as the forwarder), so it shares the server UI pages, with the status page reading SENSOR.
- **Storage.** `/lfs/repeater/`, as the other server roles: switching between them keeps the volume, identity, ACL
  and regions.
- **Release.** Compile-only (`build.yml`) until a release adds `sensor` to `board_manifest.py`'s roles.

## Consequences

- Upstream sensor commits port by rewriting into an upstream-shaped file, as for the repeater and room server; a
  fix to code the three files share is applied three times.
- A sensor never relays; a site that needs a repeater needs a second node.
- Changing the series restarts every series; changing the rules clears their states and the queued alerts.
- With `rad on`, every sensor read (`sensor.interval`, default 60 s) also starts a Radiacode read, more often than
  `rad duty`.
- A subscribe needs a region (the request's scope or `region default`), as upstream.
- Bluetooth (central only) costs a sensor on an nRF52840 the BT host and controller; the LoRa-E5 builds without it
  at 92 % RAM.
