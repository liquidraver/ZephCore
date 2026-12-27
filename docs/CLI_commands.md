# CLI Commands

The text CLI of every ZephCore role. Commands are sent over USB serial (CDC-ACM); repeaters and room servers also take them remotely over the mesh from an admin. Commands sent remotely (non-zero `sender_timestamp`) cannot access USB-only commands. A command sent over the mesh to a repeater or room server must be printable text (UTF-8, tabs and line breaks included); one holding other control characters is dropped without a reply.

| Role | Which commands apply |
|------|----------------------|
| **Repeater** | Every section except Room Server, the two Companion sections and Observer |
| **Forwarder** | The repeater's CLI, with per-radio suffixes and `fwd` — see [Forwarder](#forwarder-zephcore-only-config_zephcore_role_forwarder) |
| **Room server** | Shares the repeater's CLI — the common commands (radio, region, password, advert, gps, etc.) plus `setperm` / `get acl` — and adds `room.post` |
| **Sensor** | The common commands plus `setperm` / `get acl`, Radiacode, and the Sensor section (`alert`, `series`, `io`, `sensor.interval`); `set repeat on` is refused |
| **Companion** | The common commands (`helpers/CommonCLI.cpp`) from USB or the app's CLI, plus Companion BLE, Companion WiFi and Companion Extras. The repeater's and room server's own commands (`setperm`, `get acl`, `discover.neighbors`, `uplink.*`, `room.post`) are not there. Over the mesh, a contact with remote CLI permission reaches only the commands upstream's companion has |
| **Observer** | Its own small CLI, USB only — see [Observer](#observer-zephcore-only). No other section applies |

**Sources:**
- `helpers/CommonCLI.cpp` — common commands shared by all roles
- `app/RepeaterMesh.cpp` — repeater-specific commands (`setperm`, `get acl`, `region`, `discover.neighbors`)
- `helpers/CommonCLI.cpp` `handleRegionCmd()` — the `region` sub-CLI (as upstream); the `region load` line reader stays in each role
- `app/RepeaterUplink.cpp` — `get`/`set uplink.*` (ESP32 uplink builds only)
- `app/RoomServerMesh.cpp` — room-server-specific commands (`room.post`)
- `app/SensorMesh.cpp`, `helpers/sensors/SensorRules.cpp` — sensor-specific commands (`io`, `alert`, `series`, `sensor.interval`)
- `app/ForwarderMesh.cpp`, `helpers/ForwarderPolicy.cpp`, `helpers/ForwarderRules.cpp` — the forwarder's side routing and `fwd`
- `src/main_companion.cpp`, `app/PowerPolicy.cpp`, `app/CompanionWifi.cpp` — companion-only commands (`v.*`, `autoshutdown`, `help`, `wifi.*`)
- `app/ObserverMesh.cpp` `handleCLI()`, `app/main_observer.cpp` — the observer's CLI and its `help` banner

> **Commands are case-sensitive**, matching Arduino MeshCore. Nothing is lower-cased before matching.

> **ZephCore-only commands** are tagged *(ZephCore only)*: Arduino MeshCore has no command of that name
> (checked against its `dev` branch at `3e3150c8`, 2026-10-04). A section whose heading carries the tag is
> ZephCore-only as a whole. Untagged commands exist upstream; where their replies, limits or behaviour
> differ here, the description says so.

> **Request-tag prefix.** If a command is longer than 4 characters and its **third** character is `|`
> (e.g. `a7|reboot`), the first three characters are stripped before dispatch and echoed back at the
> start of the reply. This is how the phone app correlates replies with requests. It means a command
> whose third character is a literal `|` cannot be sent as-is.

---

## System

| Command | Description |
|---------|-------------|
| `ver` | Firmware version and build date |
| `board` | Board manufacturer name |
| `power` | Power sources, as upstream: `batt:<mV> mV usb:<yes\|no\|n/a> solar_chg:<yes\|no\|n/a> ext:<yes\|no> charger:<yes\|no>`. `usb` is the nRF52 VBUS detect (`n/a` on other chips); no board reports a solar-charger or charging line yet, so `solar_chg` is `n/a` and `charger` is `no` everywhere. `ext` is the same signal the low-battery shutdown checks |
| `reboot` | Reboot immediately |
| `poweroff` / `shutdown` | Power the node off, as upstream: GPS, sensor and buzzer rails off, LoRa held in reset, then System OFF (the power latch released first on soft-power boards). Wake with the user button (nRF) or a power cycle — a node without a reachable button stays off until someone gets to it, so think twice before sending it over remote admin. The shutdown reason `User Request` is recorded for `get pwrmgt.bootreason`. Replies `OK - powering off`; deferred like `reboot` |
| `start dfu` | *(ZephCore only)* nRF52: reboot into the UF2 bootloader for drag-and-drop update. ESP32-S3: reboot into the ROM download mode on USB-Serial-JTAG (`303a:1001`), so ordinary `esptool write-flash` and browser flashers can reach the chip. Every other chip replies with an error and does **not** reboot — ESP32-C3/C6 and classic ESP32 never lose the port to USB OTG so esptool resets them itself, and nRF54L15/MG24/STM32WL have no USB device peripheral and are flashed over SWD |
| `start ota` | nRF52: reboot into BLE OTA DFU mode; with the [GDFU bootloader](https://github.com/jbrazio/gdfu-bootloader), into its GFSK radio DFU, replying `OK: 0x<target id>` (FICR `DEVICEADDR[0]`, the ID the bootloader beacons). ESP32 repeater (S3/C-series): start the WiFi AP + HTTP OTA server, `Started: http://192.168.100.1/update`. ESP32 companion built with `--sysbuild` (releases; not the Heltec V3, Wireless Tracker or the C6 boards): open the BLE OTA window, `BLE OTA open for 600 s`; a passkey-bonded nRF Connect Device Manager uploads `<board>-update.bin` and resets the node; the window stays open while an upload runs. Again while open: `BLE OTA already open (<n> s left)`. Every other build replies `Err: no OTA in this build - flash over USB` and does **not** reboot |
| `start gdfu` | *(ZephCore only)* ESP32 with an SX126x and an MCUboot update slot (S3/C-series repeaters, not companions): reboot into a mode that receives `<board>-gdfu.zip` (compressed; use the file as built) from a [GDFU](https://github.com/jbrazio/gdfu-bootloader) proxy over GFSK radio, replying `OK: 0x<target id>` (the last 4 bytes of the chip's MAC address, the ID it beacons), as `start ota` does on nRF52 with the GDFU bootloader. The band follows `radio`: below 600 MHz 433.175 MHz, below 900 MHz 864.1 MHz, else 915 MHz. The mesh is off meanwhile. After the update the node boots the new firmware; with no session for 10 minutes it returns to the current one. Only a package for the same board is accepted. TX power is what the proxy asks for (10 dBm until then), but never more than the node's `tx` setting. Other builds reply `Err: no GDFU target in this build` and do **not** reboot |
| `start gdfu.proxy` | *(ZephCore only)* nRF52 with the [GDFU Companion Bootloader](https://github.com/jbrazio/gdfu-bootloader#companion-bootloader): reboot into its GDFU proxy (`OK - rebooting to GDFU proxy`), which bridges the GDFU app to other nodes' radio DFU. The proxy returns to this firmware by itself (DFU button, or idle). Refused without rebooting on a GDFU target bootloader (`Err: GDFU target bootloader - use start ota`) and on any other bootloader or platform (`Err: no GDFU Companion Bootloader`). Local only on a companion, like `start ota` |
| `stop ota` | *(ZephCore only)* ESP32: stop the WiFi OTA server (`OTA stopped`) or close the BLE OTA window (`BLE OTA closed`); `OTA not active` when nothing is open, `Not supported` elsewhere |
| `clkreboot` | Set clock to a fixed reference time (15 May 2024 8:50pm UTC) then reboot. The one command that moves the clock back at once. On a board with a hardware RTC the reference time is written to the chip too, as upstream, so the reset survives the reboot |
| `powersaving` / `powersaving on` / `powersaving off` | Upstream's command and replies. On ESP32 light-sleep builds (repeaters of boards with `light_sleep: true`, companions of boards with `light_sleep_companion: true`) it gates light sleep: `off` (persisted) keeps the SoC awake, which also keeps a USB Serial/JTAG console attached; `on` allows sleep again, replying `on - After N s (console window)` while the console window is open, else `on - Immediate effect`. Default **on** on those repeaters, and prefs from firmware that stored the field without acting on it are read as on once. Default **off** on companions: a companion sleeps only after `powersaving on`, and then not while a USB host is attached, the display is on, or a Bluetooth link is not yet encrypted. nRF52/nRF54L: stored, replies `on - Immediate effect` (they always idle in System ON; `off` changes nothing). Other boards: `Board not supported` |

---

## Clock

| Command | Description |
|---------|-------------|
| `clock` | Display current UTC time |
| `clock sync` | Sync clock from the sender's timestamp. A later time is set at once; an earlier one is slewed (the clock runs at 11/12 speed until it matches, so it never goes back; reply `OK - clock slewing back <n> s`), unless it is before the firmware's build day (`ERR: clock cannot go before the build day`). Arms the 7-day mesh-time-sync suppression window. |
| `time <unix_timestamp>` | Set RTC to a specific Unix timestamp. A later time is set at once; an earlier one is slewed as for `clock sync` (reply `OK - clock slewing back <n> s`), unless it is before the firmware's build day (`(ERR: clock cannot go before the build day)`). Arms the 7-day mesh-time-sync suppression window. |

Every clock set (these commands, GPS, the app, mesh time sync, SNTP) is also written to the board's hardware RTC when it has one, so the time survives a power-off.

---

## Advertisement

| Command | Description |
|---------|-------------|
| `advert` | Send a flood-routed self-advertisement (1500 ms delay) |
| `advert.zerohop` | Send a 0-hop (direct only) self-advertisement |

---

## Neighbors

| Command | Description |
|---------|-------------|
| `neighbors` | Display current neighbor list |
| `neighbor.remove <pubkey_hex>` | Remove a neighbor entry by its public key. A prefix is accepted — the hex is truncated to at most 32 bytes and matched at whatever length you give. **Repeater only in effect:** `RoomServerMesh` does not override `removeNeighbor`, so on a room server this replies `OK` and does nothing. |
| `discover.neighbors` | *(repeater only)* Broadcast a node discovery request to find nearby nodes; responses are collected for 60 s (as upstream `bf9c6cb5`). Takes no arguments — anything after it replies `Err - discover.neighbors has no options`. A repeater with `repeat off`, or with both advert intervals at `0` (a hidden node, as upstream `f19733e4`), does not answer. Not implemented on room servers. |

---

## Security & Access Control

| Command | Description |
|---------|-------------|
| `password <new_password>` | Set the admin password (**max 15 characters**). An empty one is refused: a stored empty admin password matches no login, so admin is then only reachable through the ACL (`setperm`) or the serial console. One equal to the guest or read-only password is refused with `Error, must differ from guest and ro passwords` (as upstream) |
| `setperm <perms_hex> <pubkey_hex>` | *(ZephCore only)* Set ACL permissions for a node (app format: 2-char hex perms first). A small-order key (the all-zero key among them) is refused with `Err - invalid params`, and so is an empty or one-character key prefix when removing (perms 0), which would have matched the first entry (upstream `73afcffa`) |
| `setperm <pubkey_hex> <perms_dec>` | Set ACL permissions for a node (Arduino format: pubkey first, decimal perms) |
| `get acl` | *(USB only)* List all ACL entries, as upstream: `ACL:` then one `<perms hex> <public key hex>` line per entry, printed straight to the console (the `  -> ` reply line is empty). Guest entries (permissions 0) are skipped. |

> **Password length:** admin, guest and read-only passwords are capped at **15 characters** (16-byte storage incl. NUL; same limit as Arduino MeshCore). The login-send path silently truncates anything longer, so a password >15 chars will never authenticate. Applies to `set guest.password` and `set ro.password` as well.

> **`allow.read.only` is room-server only.** `RoomServerMesh.cpp` is its sole consumer; `RepeaterMesh.cpp` never reads it, so on a repeater the setting silently did nothing. The CLI now only exposes it on `CONFIG_ZEPHCORE_ROLE_ROOM_SERVER` builds — a deliberate divergence from Arduino MeshCore, whose shared CommonCLI offers the knob on every role. The pref itself is unchanged: it stays byte 114 of the on-flash prefs layout, identical to Arduino's, so existing prefs files are unaffected.

> **Guest access differs by role, matching Arduino MeshCore.** On a **repeater**, an empty `guest.password` (the default) means *open* guest access — a blank submitted password logs in as `PERM_ACL_GUEST`, which cannot run CLI commands or read the access list, so it gets login plus status/telemetry only. On a **room server**, an empty `guest.password` *disables* guest login, so a room is never accidentally left open; to run an open room use `set allow.read.only on`, which grants read-only (`PERM_ACL_GUEST`), not post rights. Set a non-empty `guest.password` to require one on either role. On both roles a login never lowers the role of a saved client (admin, or a role `setperm` gave); lowering is `setperm`'s.

> **Read-only password (repeater, upstream 1.19).** A login with `ro.password` gets the read-only role. Guest and read-only logins are *shared-password* logins: kept in RAM only, never saved to the ACL, and when the ACL is full they replace only another unsaved entry, never a saved one (a refused login gets no reply). A password login evicts the least active unsaved entry first, then the least active non-admin; with every slot an admin the login is refused. `setperm` on a shared-password client makes it a saved entry.

---

## Room Server

| Command | Description |
|---------|-------------|
| `room.post <message>` | Post a message to the shared room as the server itself (system post). Pushed to clients like any other post. |
| `set repeat on` | Replies `ERR - repeat now deprecated`, as upstream (1.18.0): a room server never forwards other nodes' packets. `set repeat off` and `get repeat` are the common commands |

---

## Sensor (`CONFIG_ZEPHCORE_ROLE_SENSOR`)

Upstream's sensor role. Every `sensor.interval` seconds the node reads its telemetry (battery, MCU temperature, every
sensor `sensor list` shows, the Radiacode), pushes it to subscribed clients whose minimum change it passed, records the
series and checks the alerts. Alert, series and interval settings are saved in the `sensor` file next to the region map.

| Command | Description |
|---------|-------------|
| `io` | Read the board's user I/O bits, hex: the outputs as last written, the inputs as they read now. The lines and their bits come from the board's `zephcore,user-io` devicetree node (`dts/bindings/gpio/zephcore,user-io.yaml`); `0` on a board without one, as upstream |
| `io <hex>` / `io s <hex>` / `io r <hex>` / `io t <hex>` | Write the bits / set / reset / toggle the given bits; replies the new value. Input bits ignore writes. Outputs start inactive at boot and are not saved. `Err - bad params` |
| `set repeat on` | Replies `ERR - repeat now deprecated`, as the room server: a sensor never forwards other nodes' packets *(ZephCore: upstream's sensor can be switched to repeat)* |
| `alert` / `alert list` | *(ZephCore only)* The alert rules, one per line: `1 ch1 volt<3.4 clr3.5 hi Battery is critical!`, ` *` after an active one. `> no alerts` |
| `alert add <ch> <type> <below\|above> <threshold> <clear> <hi\|lo> <text>` | *(ZephCore only)* An alert on telemetry channel `ch` (1 = the node itself; `get` the telemetry to see the others), value `type`: `volt`, `temp`, `hum`, `press`, `curr`, `power`, `lux`, `alt`, `analog`, `generic`, `pct`, `dist`, or the LPP number. It goes active when the value passes the threshold and inactive only once it is back past `clear` (at or above the threshold for `below`, at or below for `above`). `hi`: sent to each admin with the high-priority alert permission, up to 4 tries each until ACKed; `lo`: one try to each with the low-priority one. Sent direct when the admin's path is known, else flooded in the default scope, as upstream. Text up to 40 characters. Up to 4 rules (`CONFIG_ZEPHCORE_SENSOR_MAX_RULES`). Default: upstream's `1 volt below 3.4 3.5 hi Battery is critical!` and `1 volt below 3.6 3.7 lo Battery is low` |
| `alert del <n>` | *(ZephCore only)* Remove rule n (as `alert` numbers them). Any change of the rules clears the active states |
| `series` / `series list` | *(ZephCore only)* The recorded series: `1 ch1 volt 300s x288` (channel, type, interval, slots) |
| `series add <ch> <type> <interval> <slots>` | *(ZephCore only)* Record a value every `interval` seconds (10 s to 1 day), `slots` deep, for the min/max/avg request. All series share `CONFIG_ZEPHCORE_SENSOR_SERIES_SLOTS` (576) slots; up to 4 series. Default: upstream's battery, `1 volt 300 288` (a day). Any change of the series starts every series over |
| `series del <n>` | *(ZephCore only)* Remove series n |
| `get sensor.interval` / `set sensor.interval <s>` | *(ZephCore only)* Seconds between reads, 10 s to 1 day; default 60, upstream's fixed value. Each read also starts a fresh Radiacode read when `rad` is on |

Clients: telemetry (any login; guests get the base values, shared-password logins no position), min/max/avg over a
window and subscribe/unsubscribe (read-only and above; a subscribe needs a region: the request's scope or `region
default`), the access list (admin).

Floods, as upstream's sensor: an alert or a subscription push goes direct when the client's path is known and is
flooded (in the default scope or the subscription's) when it is not; the periodic flood advert is off by default
(`flood.advert.interval` 0, upstream's sensor value, where other roles default to 47 h). Admins get both alert permissions when first saved; `setperm` sets them (bit 6 =
low-priority alerts, bit 7 = high-priority).

---

## Region Filtering

Regions control which flood packets the repeater forwards. The region tree is hierarchical; the wildcard `*` region is the root.

| Command | Description |
|---------|-------------|
| `region` | Export the current region map (indented text tree) |
| `region load` | Enter interactive region load mode. Paste indented region lines; send a blank line to commit. Any unindented command (e.g. `reboot`) aborts the load without committing, and then runs |
| `region save` | Save the current region map to persistent storage |
| `region def <token> [...]` | Cursor-walk bulk region builder — define a hierarchy in one line (see below) |
| `region put <name> [<parent>]` | Create a region; default parent is the wildcard root. Flood is **allowed** by default (use `region denyf` to deny) |
| `region remove <name>` | Remove a region (must have no children). Removing the default region also ends the default scope at once |
| `region get <name>` | Show a region's parent and flood-allow flag |
| `region home [<name>]` | Get (no arg) or set the home region |
| `region default [<name>\|<null>]` | Get (no arg), set, or clear (`<null>`) the default flood scope. Originated floods (self-adverts, etc.) are scoped with this region's TransportKey. Auto-creates the region if it doesn't exist and persists immediately |
| `region allowf <name>` | Allow flood packets in a region (clears deny-flood flag) |
| `region denyf <name>` | Deny flood packets in a region (sets deny-flood flag) |
| `region list allowed` | List all regions that allow floods |
| `region list denied` | List all regions that deny floods |

**Un-scoped floods:** plain floods, and transport floods whose first code is `0` (no region computes `0`; as upstream 1.18.0). The wildcard `*` decides them: `region denyf *` stops forwarding them, and `flood.max.unscoped` limits their hops. Upstream applies neither to the code-`0` case; ZephCore applies both. A reply to such a request is sent un-scoped.

**Region load format:** one region per line, indented with spaces to indicate depth. Append `F` after the name to mark flood-allowed (otherwise flood is denied by default).

**`region def` format:** space-separated tokens; a cursor starts at `*`. Each token is `name` (create child of cursor, advance cursor to it) or `name|jump` / `name,jump` (create child of cursor, then move cursor to the existing region `jump`). Does **not** auto-save — follow with `region save`. Reply is the updated region tree. Example — branched tree: `region def west pnw or pdx|pnw wa sw-wa`. Example — flat list: `region def west|* pnw|* or|* pdx|*`.

---

## Request Filter (ZephCore only; repeater and forwarder)

Automated tools that poll or log in to a node that never answers (it is gone, or drops the requests) keep
flooding the whole mesh with requests. The repeater tracks flood requests (REQ) and logins (ANON_REQ) per pair of
requester and target. When a pair has had **8 requests with no reply over at least 2 hours**, it is *dead*: the
repeater forwards **one of its requests per hour** and refuses the rest. Any reply from the target to the requester
(a response, a path return or a message, flooded or direct) makes the pair live again at once. A refused request
waits at most an hour for the next forwarded one, so a target that comes back is found. A pair whose target has
answered is dead only after **7 days** without a reply, so nobody can silence a working pair by sending requests in
its name.

Direct messages, channel messages, ACKs, path returns, adverts, direct-routed packets and requests addressed to
this repeater are never refused. Requests are matched on what the packet shows: a request's 1-byte source and
destination hashes, a login's first 4 bytes of the sender key and the destination hash.

| Command | Description |
|---------|-------------|
| `filter` / `filter status` | `> on, pairs 43/128, dead 7, refused req:1000 anon:234, probes 56, timed out 3, sweepers on 1, refused 87`: the switch, pairs tracked, dead pairs, requests and logins refused, requests of dead pairs forwarded (probes), pairs forgotten after 7 days unheard, then the sweeper switch, sweepers now and their requests refused. Counters since boot, `clear stats` or `filter clear` |
| `filter on` / `filter off` | Default **on**. Off only stops the refusals (both rules): the pairs and requesters are still tracked, and switched on again the filter acts on what it has learned. Saved in `prefs.json` |
| `filter sweepers on` / `filter sweepers off` | Default **on**. The sweeper rule alone: off, sweepers are still tracked and shown but only the dead-pair rule refuses. Saved in `prefs.json` |
| `filter dead` | Sweepers first, then dead pairs, most refused first: `> bf>* u212 3m b1>80 r47 5m 3e2fc4ff>af r812 2h`. A sweeper is the requester `>*`, its requests since the last reply to it and the time since it was last heard; a pair is requester `>` target (a login shows 4 bytes of the sender key), its refused requests and the time since it was last heard |
| `filter top` | Pairs by request rate, answered ones included: `> 22>67 40/h dead ec>bc 12/h 5f>80 2/h u5`. `dead`, or `u<n>`: n requests without a reply so far. The rate is an estimate that decays by half every hour; `128+/h` means at least that |
| `filter clear` | Forgets every pair and requester and zeroes the counters; the switches stay as they are |

**Sweepers.** A requester that sweeps many targets, asking each only now and then, never builds a dead pair. The
filter also follows each requester across all its targets: one with 16 requests to at least 8 different targets
over at least 2 hours and no reply to it in that time is a sweeper. A sweeper gets one request forwarded per hour,
whatever the target; requests to a target that has answered it still pass. A reply to it (a RESPONSE, PATH or TXT
to its hash) from one of the targets it asked ends this at once; traffic to another node that shares its hash does
not. 16 requesters are followed, in RAM only (not kept across a
restart); one not heard for a day is forgotten, and a full table lets the one with the fewest unanswered requests go.

A list that does not fit a remote reply ends in `+`. 128 pairs are tracked; when the table is full, a one-off pair
makes room before a busy or dead one. A pair not heard for 7 days is forgotten. The table is kept in
`/lfs/repeater/filter`, so a repeater that restarts (a solar node in winter) keeps what it learned; time switched
off does not count. Packet-logging builds print a `DEAD` line for each refused request and `FLT` lines for every tracked request (`verdict=sweep` when the sweeper rule refused it), every change of a pair and, hourly, the whole table.

---

## Statistics & Logging

| Command | Description |
|---------|-------------|
| `clear stats` | Reset all statistics counters |
| `stats-core` | *(USB only)* Display core mesh statistics |
| `stats-radio` | *(USB only)* Display radio statistics |
| `stats-packets` | *(USB only)* Display packet statistics |
| `log start` | Enable packet logging to file |
| `log stop` | Disable packet logging |
| `log erase` | Erase the log file |
| `log` | *(USB only)* Dump the full log file to USB serial |
| `erase` | *(USB only)* Factory reset: erase the entire LittleFS volume, the BLE-bond NVS, and external QSPI flash, then reboot |

> **`erase` is a true factory reset.** It flattens `lfs_partition` (identity, prefs, ACL,
> region map, logs), `storage_partition` (BLE bonds) and `qspi_storage_partition` where
> present — not just the files under `/lfs/repeater/`. The node comes back with a new
> identity and default prefs. Erasing the volume rather than unlinking files is what makes
> it able to recover a volume another firmware has written into: on nRF52840 the Adafruit
> core's filesystem (used by Arduino MeshCore and Meshtastic) sits at 0xED000, inside our
> `lfs_partition`, and its format scribbles the top 7 blocks of our volume. Switching
> between Arduino-core firmware and ZephCore on nRF52840 needs an erase in **both**
> directions — `tools/formatter` or a full chip erase.

---

## GPS

| Command | Description |
|---------|-------------|
| `gps` | GPS status, upstream's form (1.18 GPS rework, `6c9600e1`): `> on, <activity>, <last fix>, <mode>` or `> off, <mode>`. Activity: `active` (acquiring), `waiting` (asleep between duty-cycle fixes), `inactive`. Last fix: `N sats <age> ago` or `no fix` (age in `s`, `m` or `h`, rounded down). Mode: `continuous` or `periodic (Ns)` (`gps period`). `Error, gps provider not found` when there is no GPS, which also covers a boot probe that heard no NMEA within 10 s of the first power-on (no module fitted), until the next boot. Upstream's `off(hw)` (a hardware GPS switch) does not occur here |
| `get gps` | *(ZephCore only)* The detail: `> on state=<off\|standby\|acquiring> sats=N fix=Ns ago lat= lon=`, or `no fix next=Ns` (seconds to the next wake); `> off`; `> not found` where `gps` says `Error, gps provider not found` |
| `gps diag` | Receiver liveness, in upstream's key form: `> req:<0\|1> en:<0\|1> ok:<n> sat:<n> fix:<0\|1> fa:<ms\|never> bc:<n> sc:<n>`. `req` is the requested setting, `en` the module powered and searching (0 in duty-cycle standby), `ok` NMEA sentences the driver has parsed since boot (a count that stops rising means the module or its UART went silent, whatever `sat` says), `fa` the age of the last validated fix, `bc`/`sc` module power-on/off counts. Upstream's UART byte and bad-checksum counters are absent: the GNSS driver only passes valid sentences. Module configuration results are `get gps diag` |
| `gps sync` | Take a fresh fix now (wake the GPS or extend its window); the fix sets the clock. `OK`; `Error, gps is off` (upstream instead waits for the next fix) / `Error, gps provider not found` |
| `gps fix` | The last fix, upstream's form: `> Fix (N sat): <lat>, <lon>` while the fix is live (acquiring, a fix in the last 2 s), `> Fix <age> ago (N sat)[, acq <t>]: <lat>, <lon>` otherwise, `> No fix[, acq <t>]` before any fix since boot. `acq` is how long the current acquire window has run, shown while acquiring |
| `gps once` / `gps once -s` | A fix now. GPS off: powered on for one acquire window (the long cold-start one) and off again after a validated fix or the timeout, `OK - turning on and acquiring`; nothing is saved, and `gps on` during the window keeps it on. In duty-cycle standby: woken now, `OK - waking gps`. Already acquiring: the window is extended as `gps sync`, `OK - gps already on`. `-s` is accepted and changes nothing: every validated fix sets the clock here. `Error, gps provider not found` without a GPS |
| `gps period` / `gps period <value>` | The acquisition period, upstream's name for `set gps duty`: the same setting. `> 0 (continuous)` or `> N` (seconds). A value is digits with an optional `s`, `m`, `h` or `d` (`30m`, `48h`, `2d`); `0` = continuous. Setting it also turns the GPS on (saved), as upstream; clamped like `set gps duty` (10 s to 1 week), so `gps period 5` stores 10. `Error, invalid gps period` / `Error, gps provider not found`. Stored in prefs.json as `gps.int`; upstream's new `gps.period` key is not written, so the prefs.json format is unchanged |
| `gps firstfix` / `gps firstfix <value>` | Limit of a first-fix acquire window, upstream's command (#3823): `> N` (seconds) or `> 0 (no limit)`. A value takes `gps period`'s syntax (`30m`, `1h`); `0` = search until a fix; at most `1d`. `OK`, `Error, invalid first fix timeout`, `Error, gps provider not found`. Saved (`gps.ffix`); unset, the build default (`CONFIG_ZEPHCORE_GPS_FIRST_FIX_TIMEOUT_SEC`, 300 s) applies, where upstream's default is 1 h. A first-fix window under way takes the new value at once, counted from its start. **Where upstream differs:** upstream applies it to periodic windows until the first fix since boot; here it is the window after enable and, on a companion, every window after a full power-off (`set gps standby`), the first window of a repeater included. A `gps once` window stays bounded with `0` (by the build default) |
| `gps fix_stats` | Time to first fix, upstream's form: `> ttf:<last>/<max> ok:<n> miss:<n>`. `ttf` is the time from the start of an acquire window to its first good fix (4+ satellites, rounded to the second, one unit), `-` before any; `ok` / `miss` the current run of windows that got a fix / ended without one. A window that `gps off` cuts short counts as neither. RAM only, since boot |
| `gps guard` | *(builds with `CONFIG_ZEPHCORE_GPS_GUARD`, as upstream's `GPS_GUARD`)* Anti-spoofing guard status: `> <fix> time <time>`. Fix: `ok Nsat` (trusted), `settle n/5` (consistent fixes so far), `rej <coord\|sats\|hdop\|region\|fence\|jump>[ <d>km]` (`coord`: latitude beyond 90 or longitude beyond 180 degrees), `no fix Nsat`. Time: `ok +Ns` (last GPS time taken, offset to the clock), `wait` (taken before, no current trusted fix to check again, e.g. asleep between fixes), `rej <nofix\|range\|step>[ Ns]`, `-` (none yet). `... ALERT gps-clk +Ns Mm` while a trusted fix has disagreed with the clock by the same offset for an hour or more; `> off` when off. `Error, gps guard not supported` without a GPS |
| `gps guard on` / `gps guard off` | Turn the guard on or off; saved (`gps.guard`, default on). Off: every fix and GPS time is taken, as a build without it. `OK` |
| `gps guard accept` | While a time alert is up: take the GPS time and set the clock. `OK - clock set from GPS`; `Error, no time alert`; `Error, no current trusted fix with the alerted time` |
| `gps fence` / `gps fence <metres>` | Radius around the reference position (`gps ref`) outside which fixes are rejected; `0` = off, at most 20000000. Default `CONFIG_ZEPHCORE_GPS_GUARD_FENCE_M` (1000); a value set here is saved (`gps.fence`). `> N`; `OK` / `Error, invalid fence` |
| `gps ref` | The fence's reference position, `> <lat>, <lon>`: the configured `lat`/`lon` on a repeater or room server, following `set lat`, `set lon` and `gps setloc`. A companion has none (`0.000000, 0.000000`, fence off): its lat/lon follows the GPS, as upstream |
| `gps on` | Enable GPS module. `OK` / `Error, gps toggle not found` |
| `gps off` | Disable GPS module, `OK`. Persisted: a repeater or room server with GPS off stays off across reboots. A full power-off on every board (nothing is kept powered for a fast restart, so the fix after `gps on` is a cold start with the long acquire window). Boards whose GPS has no power line (RAK4631, RAK3401 1W, Station G2) put the module to sleep over UART |
| `gps setloc` | Update stored latitude/longitude from the last GPS fix (unchanged if there has been none since boot). `OK` |
| `gps advert` | Show current location advertising policy: `> none`, `> share` or `> prefs` |
| `gps advert none` | Do not include location in advertisements. `OK`; `Error, invalid policy` for anything else |
| `gps advert share` | Include live GPS location in advertisements |
| `gps advert prefs` | Include stored lat/lon from prefs in advertisements. `get advert.loc` / `set advert.loc` are the same setting under upstream's newer name |
| `set gps duty <sec>` | *(ZephCore only)* The setting upstream calls `gps period` (seconds only, does not turn the GPS on). GPS duty interval (standby seconds between fixes). `0` = always-on (continuous; streams fresh fixes, can download a full almanac). Floor 10s, cap 604800 (1 week). Persists to flash, applied live. |
| `set gps duty default` | *(ZephCore only)* Reset GPS duty to the role default (repeater/room/sensor 48h, companion 300s) |
| `set gps standby <sec>` | *(ZephCore only)* Every board. Duty intervals up to `<sec>` keep the GPS module's state between fixes (a fix in seconds on wake); longer intervals power it off fully (cold start, minutes, but no draw in between) and give each wake the long acquire window (`gps firstfix`, 300 s by default, on a companion instead of 120 s; servers always use 300 s after their first window). `0` = always power off fully. Default 3600. Cap 604800. Persists to flash; applies at the next standby. What "keeps its state" means depends on the board: backup sleep with the RTC supply kept (T1000-E, MeshTracker X1), the module's standby pin with the supply kept (SenseCAP Solar). A board with a single way to switch its GPS off (a bare supply switch, a bare standby pin such as the Wio Tracker L1, or the UART sleep command) does the same on both sides of the limit. |
| `set gps standby default` | *(ZephCore only)* Reset the standby threshold to 3600 s |
| `set gps diag <0\|1\|on\|off>` | *(ZephCore only)* Arm GPS module-configuration diagnostics (see below). Not persisted — clears on reboot |

**GPS configuration diagnostics.** At boot the firmware configures the GNSS module — constellations, AssistNow/EASY, minimum elevation, fix rate — and on modules driven over raw NMEA those commands are sent **blind**: nothing reads the module's reply, so a silently rejected configuration is indistinguishable from a working one. These two commands make that visible.

```
set gps diag 1        # arm it
gps off               # power-cycle the module...
gps on                # ...which re-runs configuration and records the result
get gps diag          # read it back
```

Sample reply:

```
> diag=on cfg=uart age=910s rx=120 mod=URANUS5 sent=12/336B sys=G3/R4/E0/B3/?0
```

- `rx=` NMEA sentences the driver has parsed. **Check this first** — it is the only field that cannot be misread. Non-zero means the module is alive, at the right baud, and talking, so anything still wrong is signal or antenna. Zero means nothing is arriving at all, and no antenna work will help
- `cfg=` which path ran — `uart` (raw PMTK+PCAS+UBX), `api` (driver GNSS API), `blind` (neither available), or `never-run`
- `mod=` module identification, from a CASIC `$GPTXT` version reply or a u-blox `$PUBX` poll response, or `no-reply`. Only an explicit software-version token is accepted as an identity — TXT sentences also carry warnings, and a warning reported as an identity is worse than no answer
- `sent=` commands/bytes written to the module (UART path), or `sys_ret=`/`rate_ret=` return codes (API path)
- `sys=` tracked satellites per constellation from GSV talker IDs: **G**PS / GLONASS (**R**) / Galileo (**E**) / **B**eiDou / other. A constellation that stops reporting for 30 s decays to zero rather than showing a stale count

`sys=` totalling more than `sats=` in `get gps` is expected, not a discrepancy: GSV counts satellites **tracked**, GGA counts satellites **used in the fix solution**.

**`rx=` first, then `mod=`.** `rx=` is the only field that cannot be misread: non-zero means the module is alive, at the right baud and talking, so anything still wrong is signal or antenna; zero means nothing is arriving at all. `mod=` then tells you whether the module *heard* us — everything on this transport is written blind, so a module that hears nothing looks exactly like one that hears everything and ignores it. `mod=no-reply` with `rx=` climbing means the receive direction works but our transmit does not reach it: wiring or pin assignment, not configuration.

**`sent=` proves transmission, not acceptance.** Only `sys=` shows what the module actually did. A module still running its factory or previously saved configuration reports `G` non-zero with the rest at `0`. Note `B0` is expected on u-blox M8 (BeiDou is deliberately disabled — only three major constellations can run concurrently), and `?0` is normal outside Japan (QZSS is regional).

The generic-NMEA path sends three protocols — PMTK (MediaTek), PCAS (CASIC: Quectel L76K/L76KB, Air530Z) and UBX (u-blox) — because a WisBlock-style GPS slot can hold any of them and each family ignores what it does not understand. Related build option: `CONFIG_ZEPHCORE_GPS_NAV_MODE` sets the CASIC navigation dynamic model (`$PCAS11`), defaulting to stationary for repeaters and room servers and automotive otherwise. It is worth setting because that model is stored *in the module* and survives reflashing the host — a slot module that previously lived in another device can arrive stuck in an airborne model that quietly degrades fixes on a fixed site. CASIC modules do not save the other settings, so about a second after every GPS power-on (`gps on` and each duty-cycle wake) the sentence selection, navigation model and constellation set (`$PCAS03`, `$PCAS11`, `$PCAS04`; on generic-NMEA boards also MediaTek's constellations, EASY and AIC) are written again; a board whose standby cuts the supply would otherwise fall back to GPS + BeiDou after its first sleep. Every GNSS board does this by default (`CONFIG_ZEPHCORE_GPS_REAPPLY`); other receivers ignore the sentences.

Caveats: the `sys=` tally needs `CONFIG_ZEPHCORE_GPS_SAT_DIAG` (default on for repeaters, off for companions to save RAM) — the reply says so when built without it. Only the raw-UART path is re-run on `gps on`; boards with a real GNSS driver (Air530Z, LC76G) keep reporting their boot-time result, because that path goes through `modem_chat_run_script()`, which is safe only at boot. On those boards `E0` is also expected — the Air530Z driver supports GPS/GLONASS/BeiDou but not Galileo, and the firmware falls back automatically.

---

## Sensor Settings

| Command | Description |
|---------|-------------|
| `sensor list [<start_idx>]` | List custom sensor settings, one `name=value` per line; when the reply is full it ends with `... next:<idx>` (pass that index to continue) |
| `sensor get <key>` | Get a custom sensor setting value by key |
| `sensor set <key> <value>` | Set a custom sensor setting value |

As upstream, the one setting is `gps` (`0`/`1`), listed only on a board with a GPS; `sensor set gps_interval <sec>` also works and sets the duty interval. Neither is saved — `gps on|off` and `set gps duty` are.

---

## Radiacode (ZephCore only; repeater and room server with `boards/common/radiacode.conf`, every sensor with Bluetooth)

A Radiacode dose-rate meter read over Bluetooth: the node scans for the first Radiacode it hears (by its service
UUID), connects, reads, and disconnects; the address is kept until a connect fails. A read takes 2-5 s. Builds
without the fragment answer `unknown config`.

| Command | Description |
|---------|-------------|
| `get rad` | Starts a fresh read, as a telemetry request does (none if one started in the last 30 s), and shows the last one: `> 0.08 µSv/h, 806 cpm, 24.2C, bat 96%, 226.5 µSv, rssi -62, 3m ago` (dose rate, count rate in counts per minute, the meter's temperature, its battery and its accumulated dose, the Bluetooth link's RSSI in dBm during that read, then the age of the read). `µ` is U+00B5 in UTF-8: a terminal set to another code page shows `Âµ`. Battery and accumulated dose appear once a read has caught the meter's live record of them, which it sends only every few minutes; until then they are left out, and after that the last one is kept. `, reading` while a read is under way (so right after a `get rad` that started one; ask again a few seconds later for the new value), `, err: <why>` after a failed one (`no radiacode found`, `connect failed`, `timeout`, `disconnected 0x08 at req 2`: the Bluetooth HCI reason and the step, ...). `> off`; `> on, no reading yet` |
| `get rad duty` | `> N` (seconds) or `> 0 (on request)` |
| `set rad <on\|off\|default>` | Default **off**. Reads on or off; on reads at once. Off: no scanning or connecting at all. Saved (`prefs.json` `zc.rad`) |
| `set rad duty <period\|default>` | Default **3600**. Seconds between reads, `gps period`'s syntax (`30m`, `1h`); `0` = only when telemetry is requested. Clamped to 30 s - 1 week (`set rad duty 10` stores 30). Saved (`zc.rad_int`). `OK - rad duty=N s`, `Error, invalid rad duty` |

Telemetry (any login but guest, as every environment sensor; guests get base telemetry only) carries the last read on the
next free channel after the environment sensors, in this order: dose rate in uSv/h (analog input, 0.01 steps),
count rate in counts per minute (generic sensor), the meter's temperature, its battery (percentage) and its
accumulated dose in whole uSv (generic sensor). Each such request, and `get rad`, also starts a fresh read, unless one started
in the last 30 s, so asking again a few seconds later returns a fresh value.

---

## Radio (Temporary Override)

| Command | Description |
|---------|-------------|
| `tempradio <freq>,<bw>,<sf>,<cr>,<timeout_mins>` | Apply temporary radio parameters; automatically reverts after `timeout_mins` (1–35000, about 24 days; longer is refused). Constraints: freq 150–2500 MHz, bw a LoRa bandwidth: 7.8, 10.4, 15.6, 20.8, 31.25, 41.7, 62.5, 125, 250 or 500 kHz (LR1110 boards start at 10.4, LR2021 boards at 31.25 and also take 203, 406, 812 and 1000, SX127x boards start at 62.5). Any other value is refused, sf 5–12, cr 5–8. Saved prefs are never mutated — concurrent `set` commands and reboots both restore the real saved values. That now covers adaptive CAD too: the visited preset runs at its own base detPeak (the learned offset addresses a different ladder there), the staircase is suspended for the duration so no visitor value can reach prefs, and the revert restores the learned offset. `get cad` shows `a:tmp` while the window is open. The anti-mute TX-starvation safety still runs, on the visitor's offset. |

---

## Forwarder (ZephCore only; `CONFIG_ZEPHCORE_ROLE_FORWARDER`)

The forwarder is one node on two radios: side `a` is the `lora0` radio, side `b` the `lora1` radio (fixed to the
hardware; renaming a side does not change it). It takes the repeater's whole CLI. Each radio has its own copy of the
keys below; everything else is the node's and is the same on both sides (ADR 0015). How it works, setup and
rule examples: [FORWARDER.md](FORWARDER.md).

**Per-radio keys** (`get`/`set`): `name`, `radio`, `freq`, `tx`, `af`, `dutycycle`, `rxdelay`, `txdelay`,
`direct.txdelay`, `int.thresh`, `agc.reset.interval`, `cad.auto`, `cad.busycap`, `cad.ceiling`, `cad.offset`,
`cad.reset`, `cad.stats`, `probe.interval`, `lbt.cadsym`, `lbt.stats`, `freqerr`, `dc.restarts`, `extra.sf`, `radio.rxgain`,
`radio.fem.rxgain`, `rxduty`, `advert.interval`, `flood.advert.interval`, `path.hash.mode`.
**Per-radio commands**: `tempradio`, `advert`, `advert.zerohop`, `stats-radio`, `stats-packets`,
`discover.neighbors`.

| Where the line comes from | Per-radio key without suffix | `.peer` suffix | `.a` / `.b` suffix |
|---|---|---|---|
| Remote admin over LoRa | the side you are logged in through | the other side | that side |
| USB serial | refused: `Err - <key> is per radio, use <key>.a or <key>.b` | refused | that side |

The suffix goes on the key or command word: `set freq.b 869.432`, `get name.peer`, `set radio.a 869.618,62.5,8,5`,
`tempradio.b 869.4,62.5,7,5,10`, `advert.zerohop.b`, `stats-radio.a`. A shared key with a suffix is refused
(`Err - <key> is shared by both radios, no suffix`). Over serial, `advert` and `advert.zerohop` without a suffix
send from both radios, and `clear stats` always clears both; the reply then has an `a:` and a `b:` line.
`neighbors` lists both radios' neighbours, each line ending in `:a` or `:b`. `get role` answers `forwarder`.

### `fwd` — what crosses between the radios

Rules are checked after the repeater's own forwarding checks (hop limits, regions, `loop.detect`, `filter`), only
for packets that would cross. First match wins; with no match the default applies. A new forwarder has no rules and
`default deny`: nothing crosses until rules are added. Rules persist in `/lfs/repeater/fwd`.

| Command | Description |
|---------|-------------|
| `fwd` / `fwd list [n]` | The rules, numbered, from rule `n` on (for replies too long for one radio packet), and the default |
| `fwd add <dir> <allow\|deny> [field ...]` | Append a rule. `<dir>` is `a>b`, `b>a` or `both` |
| `fwd ins <n> <dir> <allow\|deny> [field ...]` | Insert a rule at position `n` |
| `fwd del <n>` | Delete rule `n` |
| `fwd default allow\|deny` | What a packet no rule matches gets |
| `fwd clear` | Delete every rule; the default stays |
| `fwd stats [n]` | Packets carried each way (`a>b:`, `b>a:`, counted when queued on the far radio), then how often each rule and the default decided, since boot |
| `fwd help` | Syntax summary |

Fields (all given must match):

| Field | Matches |
|---|---|
| `route=` | `flood` (both kinds), `uflood` (un-scoped), `tflood` (region-scoped transport flood), `direct`; a comma list |
| `type=` | payload type: `req`, `resp`, `txt`, `ack`, `advert`, `grp_txt`, `grp_data`, `anon_req`, `path`, `trace`, `multipart`, `control`, `raw`; a comma list |
| `region=` | the packet's transport code is the region's. `#name`, or a bare name, is the public hashtag region; `$name` is a private region from the region map |
| `channel=` | a `grp_txt`/`grp_data` packet that verifies with the channel: `#name` (hashtag channel) or the 32-hex-char key. The hash byte and the MAC must both match |
| `hops<=` (or `hops=`, the same) | the hop count as received, 0–63 |

A direct packet only reaches the rules when the forwarder is its next hop, and not when the hop after the forwarder is
a neighbour heard only on the radio it arrived on, so `fwd add both allow route=direct` carries replies and paths without
carrying another node's direct traffic. A region-scoped flood reaches the rules only if its region is in the region
map with floods allowed (`region put`), as on a repeater. The filter of a meshcore-forwarder that carries all direct
traffic and floods of region `#cs` or channels `#cs`/`#hamradio`:

```
region put #cs
region save
fwd add both allow route=direct
fwd add both allow region=#cs
fwd add both allow type=grp_txt channel=#cs
fwd add both allow type=grp_txt channel=#hamradio
```

---

## Repeater Uplink (ZephCore only; ESP32 + `CONFIG_ZEPHCORE_REPEATER_UPLINK`)

These commands configure observer-style WiFi+MQTT packet reporting from repeater role.
All `set uplink.*` changes are saved immediately and only applied after reboot.

| Command | Description |
|---------|-------------|
| `get uplink.status` | Uplink runtime state: enabled flag, WiFi state, MQTT state, reboot-required flag |
| `get uplink.enable` | Uplink enable flag (`on`/`off`) |
| `get uplink.wifi.ssid` | Configured WiFi SSID |
| `get uplink.mqtt.host` | Configured MQTT broker host |
| `get uplink.mqtt.port` | Configured MQTT broker port |
| `get uplink.mqtt.tls` | MQTT TLS mode (`0`/`1`) |
| `get uplink.mqtt.user` | Configured MQTT username |
| `get uplink.mqtt.iata` | Configured IATA/site code used in MQTT topic |
| `set uplink.enable <on\|off>` | Enable or disable repeater uplink *(reboot required)* |
| `set uplink.wifi.ssid <ssid>` | Set WiFi SSID, 1-32 characters *(reboot required)* |
| `set uplink.wifi.psk <psk>` | Set WiFi password, 8-63 characters, or empty for an open network *(reboot required)* |
| `set uplink.mqtt.host <host>` | Set MQTT host *(reboot required)* |
| `set uplink.mqtt.port <port>` | Set MQTT port 1–65535 *(reboot required)* |
| `set uplink.mqtt.tls <0\|1>` | Set MQTT TLS mode *(reboot required)* |
| `set uplink.mqtt.user <user>` | Set MQTT username *(reboot required)* |
| `set uplink.mqtt.password <pass>` | Set MQTT password *(reboot required)* |
| `set uplink.mqtt.iata <code>` | Set MQTT site code *(reboot required)* |

---

## Companion BLE

Companion builds. Upstream's commands and replies (#3754); reachable over USB, from the app's CLI and, as upstream, over the air from a contact with remote CLI permission.

| Command | Description |
|---------|-------------|
| `get ble.name` | The Bluetooth name: `> <name>`, the saved one or the default `MeshCore-<node name>` |
| `set ble.name <name>` | Advertise `<name>` instead of the default, without the `MeshCore-` prefix (so apps that filter on it no longer list the node). Saved (`comp.ble_name`, up to 31 characters); `> BLE name is now <name> (reboot to apply)`. `Error, bad chars` for `[ ] \ : , ? *`, as `set name`. The advertised name is cut to 28 characters and to printable ASCII (`;` becomes `-`), as the default; a name with nothing left after that falls back to the default |
| `set ble.name` | Back to the default: `> BLE name reset to MeshCore-<node name> (reboot to apply)` |

Applies at the next boot, as upstream. Renaming the node (`set name`, the app) changes the default name at once; a saved `ble.name` stays.

---

## Companion WiFi (`CONFIG_ZEPHCORE_COMPANION_WIFI`)

Companion builds of boards whose `zephcore.yml` declares `capabilities: wifi: true` (the PSRAM ESP32-S3 boards, plus Heltec V3, Wireless Tracker and the two C6 boards with fewer contacts) join a WiFi network and serve the companion protocol over TCP on port 5000, beside BLE and USB. Upstream's commands and replies; every change applies on the next reboot. Reachable over USB, from the app's CLI and, as upstream, over the air from a contact with remote CLI permission — including `get wifi.pwd`.

| Command | Description |
|---------|-------------|
| `set wifi.ssid <name>` | Network to join (1-32 characters; spaces allowed). A longer one is refused |
| `set wifi.pwd <password>` | Its password (8-63 characters; empty = open network). Any other length is refused |
| `get wifi.ssid` / `get wifi.pwd` | The saved values (`(not set)` for no SSID) |
| `set wifi.enabled <0\|1>` / `get wifi.enabled` | Join the saved network at boot (default 1; nothing happens until an SSID is set) |
| `set wifi.clear` | Forget SSID and password |
| `get wifi.status` | `connected` once the link is up and DHCP has an address, else `disconnected` |
| `get wifi.ip` | The address the app connects to (`(not connected)` otherwise) |

---

## Companion Extras (ZephCore only)

Companion builds only. Local only: they run from USB and the app's CLI, and a remote contact gets `Unknown command` even with remote CLI permission. Every `set` here is persisted.

| Command | Description |
|---------|-------------|
| `help` / `?` | Lists the commands in this section. There is no global help |
| `get v.contact` | Whether the virtual contact that delivers device notices to the app is shown: `v.contact: on` or `off` |
| `set v.contact <on\|off\|1\|0>` | Default **on**. `off` removes the contact from the app and is the only durable way to disable its notices |
| `get v.batteryalert` | Low-battery alert threshold: `v.batteryalert: <mV> mV`, `default (<mV> mV)` or `off` |
| `set v.batteryalert <mv\|0\|default>` | `0` = off, else 1–5000 mV. `default` is the auto-shutdown threshold + 200 mV, or 3500 mV on a build without auto-shutdown. The alert is a v-contact notice, so it needs `v.contact on`; it fires on the third low reading in a row (30 s apart), never on external power, and once per discharge — it re-arms on external power, on recovery to 150 mV above the threshold, or when the threshold is changed |
| `get autoshutdown` | Low-battery power-off threshold: `autoshutdown: <mV> mV` or `autoshutdown: off` |
| `set autoshutdown <mv>` | `0` = off, else 1–5000 mV, digits only. Below it the node powers off to protect the cell, on the third low reading in a row (30 s apart) and never while externally powered. Only on builds with `CONFIG_ZEPHCORE_AUTO_SHUTDOWN_MILLIVOLTS` above 0, which is the default: 3200 on nRF52, 0 elsewhere, where both `autoshutdown` commands are absent |

---

## Observer (ZephCore only)

The observer role (ESP32, `boards/common/observer.conf`) has its own CLI and, apart from `reboot` and `erase`, none of the commands in the other sections: no `ver`, `set radio` or `set tx`. USB serial only — an observer never transmits, so there is no remote admin. A `get` replies with the bare value, without the `> ` prefix; a `set` echoes `key=value`; errors start with `ERR`. Every `set` is saved and applied at once, with no reboot.

| Command | Description |
|---------|-------------|
| `help` | Status banner (node, key, radio, WiFi and MQTT state) followed by the command list. Also printed at boot |
| `reboot` | Restart the node. Replies `OK - rebooting`, as on a repeater |
| `erase` | Factory reset, as on a repeater: erases the whole LittleFS volume (identity, name, radio, WiFi and MQTT settings) and restarts onto defaults. Replies `File system erase: OK - rebooting` |
| `get role` | `observer` |
| `get name` | Node name. Default `Observer-XXXXXXXX` |
| `get board` | Board name |
| `get version` | Firmware version and build date |
| `get public.key` | Node's public key as hex |
| `get radio` | `freq=<MHz> bw=<kHz> sf=<n> cr=<n> tx=<n>dBm` — not the comma form the other roles use |
| `get lat` / `get lon` | Configured position, six decimals, or `(not set)` |
| `get wifi.ssid` | Configured WiFi network, or `(not set)` |
| `get wifi.status` | `connected` or `disconnected` |
| `get mqtt.status` | `connected` or `disconnected` |
| `get mqtt.host` / `get mqtt.user` / `get mqtt.iata` | The saved value, or `(not set)` |
| `get mqtt.port` | Broker port (default 8883) |
| `get mqtt.tls` | `0` or `1` (default 1) |
| `get meshtimesync` | Mesh time-sync state and dry-run, same format as on a repeater |
| `set name <name>` | Node name |
| `set freq <mhz\|hz>` | 150–2500 MHz; a value above 1000000 is read as Hz (`869618000`) |
| `set sf <5-12>` | Spreading factor |
| `set bw <idx\|khz>` | Index `0`–`5` = 125, 250, 500, 62.5, 41.7, 31.25 kHz; any other number is kHz and must be a LoRa bandwidth: 7.8, 10.4, 15.6, 20.8, 31.25, 41.7, 62.5, 125, 250 or 500 kHz (LR1110 boards start at 10.4, LR2021 boards at 31.25 and also take 203, 406, 812 and 1000, SX127x boards start at 62.5). Any other value is refused |
| `set cr <5-8>` | Coding rate |
| `set lat <-90..90>` / `set lon <-180..180>` | Position in decimal degrees. Once a position is set and the name is no longer the default, the observer publishes its own advert to MQTT |
| `set meshtimesync <on\|off>` | Mesh clock consensus correction. See `MESHTIMESYNC.md` |
| `set wifi.ssid <name>` | WiFi network, 1-32 characters; reconnects WiFi |
| `set wifi.psk <password>` | WiFi password, 8-63 characters, or empty for an open network; reconnects WiFi. There is no `get` for it |
| `set mqtt.host <host>` | MQTT broker host; reconnects MQTT, as do the four below |
| `set mqtt.port <port>` | 1–65535 |
| `set mqtt.tls <0\|1>` | TLS off or on |
| `set mqtt.user <user>` | MQTT username |
| `set mqtt.password <pass>` | MQTT password. There is no `get` for it |
| `set mqtt.iata <code>` | Location code used in the MQTT topics (e.g. `BUD`); rebuilds the topics and reconnects MQTT |

---

## `get` — Read Configuration

| Command | Returns |
|---------|---------|
| `get name` | Node name |
| `get role` | Firmware role: `repeater` or `room_server` (companion builds report `companion`) |
| `get repeat` | Forwarding enabled: `on` or `off`. On a companion this is off-grid mode ([OFFGRID.md](OFFGRID.md)): `on` only while repeat is set and the node is on an off-grid frequency |
| `get radio` | Radio params as `freq,bw,sf,cr` — the same comma-separated form `set radio` takes, so a reply can be edited and sent straight back |
| `get freq` | Frequency in MHz |
| `get freqerr` | *(ZephCore only)* Carrier frequency error measured on received packets: `mean N Hz, min A, max B, K pkts`. **LR2021 only** — other radios answer `not available`. Purely diagnostic; nothing acts on it. **The mean only approximates *this* node's reference error once it is averaged over many different peers** — their individual errors cancel, ours does not — so read `K` and the min/max spread before believing it: a tight spread over a handful of packets is one chatty neighbour, not a population. Small values are the expected answer and mean there is nothing to do; LoRa tolerates carrier error up to roughly a quarter of the bandwidth before sensitivity suffers, so at BW 62.5 kHz a few hundred Hz is noise. If it is kHz-scale the correction is board-dependent: XTAL parts have `SetXoscCpTrim`, but **TCXO parts have no chip-side trim at all** (DS §6.11.4: "If a TCXO is configured, this command has no effect"), leaving only a software offset to the programmed frequency. Values beyond ±200 kHz are discarded by the driver and warn once — the field is decoded from three `GetLoraPacketStatus` bytes that DS rev 2.1 does not document, so implausible readings are evidence the field is not real on that firmware rather than a genuine measurement. Reset by `clear stats`. |
| `get tx` | TX power in dBm |
| `get lat` | Stored latitude |
| `get lon` | Stored longitude |
| `get dutycycle` | Duty cycle as percentage (e.g. "50.0%") |
| `get af` | Raw airtime factor value |
| `get txdelay` | *(ZephCore)* Contention estimate (copies heard per forward) and the LBT slot window it sizes, e.g. `> slots (est=4.2 win=16)`. Forwards and retries after a busy channel wait a random number of slots from the window; it is 16 slots, more on dense sites (up to 64) |
| `get rxdelay` | *(deprecated)* Always returns "adaptive (rxdelay deprecated)" |
| `get direct.txdelay` | *(deprecated)* Always returns "adaptive (direct.txdelay deprecated)" |
| `get flood.max` | Max flood retransmit hops |
| `get flood.max.unscoped` | Max retransmit hops for un-scoped floods |
| `get flood.max.advert` | Max retransmit hops for ADVERT floods |
| `get flood.advert.interval` | Flood advertisement interval in hours |
| `get advert.interval` | Local advertisement interval in minutes |
| `get advert.loc` | Location advertising policy: `none`, `share` or `prefs` (the setting `gps advert` shows; as upstream `bed72861`) |
| `get allow.read.only` | *(room server only)* Whether read-only clients are allowed |
| `get guest.password` | Guest access password |
| `get ro.password` | Read-only password (`> ` with nothing after it: off) |
| `get owner.info` | Owner/contact info (pipes `\|` display as newlines) |
| `get int.thresh` | Interference threshold |
| `get leds` | *(ZephCore only)* LED master switch: `on` or `off` |
| `get leds.radio` | *(ZephCore only)* Activity-LED mode: `tx`, `rx`, `all` or `off`. Appends `(no radio LED on this board)` where the board has neither a `lora-tx-led` nor a `lora-tx-pwm-led` alias |
| `get leds.hb` | *(ZephCore only)* Heartbeat-LED mode: `all`, `hb`, `unread` or `off`. Appends `(no heartbeat LED on this board)` where the board has neither `led0` nor `led1` |
| `get leds.brightness` | *(ZephCore only)* Brightness of a PWM-capable heartbeat/activity LED, `0` to `100` as a percentage. Boards without a `heartbeat-pwm-led` / `lora-tx-pwm-led` alias still report a value (nothing reads it) |
| `get buzzer` | *(Companion and room server)* Buzzer/vibration mode as `<n> (<name>)`: `0 (silent)`, `1 (sound+vib)`, `2 (vibrate)`, `3 (sound)`; upstream's companion replies `> on` / `> off`. On a companion also over the air from a contact with remote CLI permission, as upstream. Compiled out on repeater builds (`#ifndef ZEPHCORE_REPEATER`) — a repeater answers `unknown config: buzzer`. |
| `get agc.reset.interval` | Removed — replies `Removed - AGC reset not needed`. The radio driver prevents the AGC lockup on the SX1262, so no reset exists. Use `set rxduty` to cut RX current. |
| `get multi.acks` | Extra ACK transmit count (`0` or `1`) |
| `get path.hash.mode` | Path hashing algorithm: `0`, `1`, or `2` |
| `get loop.detect` | Loop detection level: `off`, `minimal`, `moderate`, or `strict` |
| `get twin.guard` | *(ZephCore only, repeater and forwarder)* Twin guard state and the damaged flood copies it has not forwarded since boot or `clear stats`: `> on, 123 refused`. Room servers and companions answer `unknown config` |
| `get lowbatt` | *(ZephCore only, repeater, room server, sensor, forwarder)* Low-battery mode: `> off, eco 3300 sleep 3200 resume 3600 mV, now 4160 mV`, with `, eco` at the end while it holds the node in eco |
| `get eco` | *(same roles)* `> on` (set by hand), `> on (low battery)` or `> off` |
| `get rad` / `get rad duty` | *(ZephCore only, `radiacode.conf` builds)* The last Radiacode read / the read period: see [Radiacode](#radiacode-zephcore-only-repeater-and-room-server-with-boardscommonradiacodeconf) |
| `get radio.rxgain` | RX gain boost: `on` or `off` |
| `get radio.fem.rxgain` | External FEM's LNA in the RX path: `on` (through the LNA) or `off` (bypassed). Default `on` |
| `get rxduty` | *(ZephCore only)* RX duty cycle mode: `0` or `1` |
| `get display.rotate` | *(ZephCore only)* Panel 180-degree rotation: `0` or `1`. Reports the **live panel state**, not the stored byte — the two differ only when a rotation was refused, which is the case worth seeing. Boards whose panel cannot rotate reply `unsupported (panel cannot rotate)` |
| `get input.rotate` | *(ZephCore only)* Joystick/D-pad axis swap: `0` or `1` |
| `get tz.offset` | Display timezone: hours from UTC, `-12`..`14` in quarter hours, printed exactly (`0.0` = UTC, `2.0`, `-3.5`, `5.75`) |
| `get gps duty` | *(ZephCore only)* Now-effective GPS duty interval in seconds (`always on (0)` when continuous) |
| `get gps standby` | *(ZephCore only)* GPS standby threshold in seconds (see `set gps standby`) |
| `get gps diag` | *(ZephCore only)* What the last GPS module-configuration attempt did — which path ran, bytes sent, and tracked satellites per constellation. See **GPS configuration diagnostics** in the GPS section for the field reference |
| `get meshtimesync` | *(ZephCore only)* Mesh time-sync state + live dry-run: on/off, eligible voter count, votes for/against, consensus skew and radius, would-be verdict (`ok`/`in-band`/`step±N`/`abstain (reason)`/`hold (reason)`; a recent clock set — manual or GPS — shows as `hold (suppressed)`, and a backward step a forward-only role would refuse is annotated `(skipped: forward-only)`), step counters, suppression countdown, and a per-sender evidence table (`prefix hops count skew E`, `E` = counted toward the verdict above). Entries that count print first, so a size-capped reply never hides the ones that explain the summary; if the table doesn't fully fit, a trailing `+N more` shows how many were left out. Sensing runs even while off, so this works as a dry-run before enabling. Over remote admin the reply is truncated to the packet size (summary always fits); the full table needs the USB CLI. |
| `get probe.interval` | *(ZephCore only)* Seconds between periodic radio measurements (noise-floor sample + CAD probe). 0 = CAD probing off |
| `get loop.wakes` | *(ZephCore only)* Debug builds only (`CONFIG_ZEPHCORE_LOOP_WAKE_STATS`, on in `debug.conf`). Event-loop wakes since boot: `wakes=N up=Ss` then a count per event bit (`bN=`, the role's `MESH_EVENT_*` bit numbers; one wake can carry several bits). Wakes per second = wakes / up. Read it twice and take the difference to measure a window. |
| `get mem [<n>]` | *(ZephCore only)* Builds with `CONFIG_ZEPHCORE_MEM_STATS` only (off by default, also in `debug.conf`). One line per call, `n` counting from 0 (the default): first the threads, `t <n> <name> prio=<p> size=<stack bytes> peak=<used> free=<unused>`, then the kernel heaps, `h <n> <address> size=<bytes> alloc=<now> peak=<max>`, then `end`. For sizing stacks and heaps against measured use; resolve a heap address with `nm` on `zephyr.elf`. |
| `get dc.restarts` | *(ZephCore only)* Duty-cycle re-arm counter — RxTimeout re-arms **plus** parked-RX watchdog recoveries, sharing one total. **Read it as a rate: divide by uptime.** A bare count is not interpretable, and the two sources it merges cost very differently. An RxTimeout re-arm is ~7 ms of deaf time (the `Calibrate(ALL)` gap in the driver's `restart_rx`) after which the chip returns to duty cycle immediately — packets, not power. A watchdog recovery means the chip sat parked in *full RX* for one to two watchdog periods (`2·(preamble+8)` symbols, floored at 250 ms) — power, not packets, since parked RX still receives. The counter cannot tell you which, so read the worst case. **Measured normal: ~250/hr on a high site at SF8/BW 62.5** (one every ~14 s), where the worst case — every event a park — costs about 3.5% of the duty cycle's savings. Nothing to act on below roughly **2000/hr**; above that the parked-RX share starts eating a meaningful fraction of the saving and it becomes worth splitting the counter to find out. A high rate means the preamble detector is tripping without a decodable packet following, which on an elevated site is usually distant marginal traffic rather than interference — cross-check `get cad.stats`, whose adaptive detPeak offset rises independently in a genuinely busy RF environment. Reset by `clear stats`. |
| `get lbt.cadsym` / `set lbt.cadsym <4\|8\|16>` | *(ZephCore only, LBT-logging builds: `lbt_logging.conf`)* LBT CAD length in symbols, for trials. RAM only; a reboot returns to 4. The node caps it so 8 preamble symbols remain (4 only at SF9 and above), the backoff slot follows it, and setting it resets the `get cad.stats` probe statistics. |
| `get cad` | Always `on` — ZephCore performs CAD/LBT unconditionally and has no enable knob. Kept as a boolean reply for Arduino MeshCore app compatibility; the real status lives in `get cad.stats`. |
| `get cad.auto` | *(ZephCore only)* Whether the adaptive-CAD staircase is acting on probe statistics (`on`/`off`). Set with `set cad.auto`. |
| `get cad.offset` | *(ZephCore only)* Operating detPeak offset from the chip family's per-SF/per-bandwidth base, signed. Also shown as `o` in `get cad.stats`, alongside the absolute peak it resolves to. |
| `get cad.ceiling` | *(ZephCore only)* Seconds a packet may be held back by listen-before-talk before it is sent without it. Set with `set cad.ceiling`. |
| `get cad.busycap` | *(ZephCore only)* Faint-tolerance / airtime cap in percent, or `0 (off)`. Also shown as `bc` in `get cad.stats`. |
| `get cad.stats` | *(ZephCore only)* Adaptive-CAD status: header (`a` auto on/off, `o` operating detPeak offset, `pk` absolute peak with family base, `sp` noise-floor RSSI burst quality as `mean-spread-dB/zero-spread-%` (plus `(burst-count rN/bN/aN/dN/cN/lN)` on the local USB console, omitted over the air to protect the 161 B reply budget, where `r` is completed RSSI reads, `b` reads the chip refused as busy, `a` bursts abandoned because of one, `d` attempts turned away before a burst even started by the duty-cycle sleep window, `c` bursts read a second time because they were a seed or 6 dB or more below the floor (the RSSI start-up dip after a receive restart), and `l` bursts dropped because even the second read lay below thermal noise — on a healthy radio `b`/`a` stay at 0, and a large `a` against a near-zero burst count is the signature of a sampler being refused rather than one losing the odd read) — a non-zero mean proves the 8 reads are independent however high the share climbs; only mean `0.0` with a high share indicts the sampler. See `ADAPTIVE_CAD.md`. `bc` busy cap), then a 3-rung window around the operating offset (`*` marks it) with probe/busy/fp/tp/u counts and false-positive rate — the three levels the knee controller reads. `u` is busy probes after which a preamble or header was seen but nothing decoded: a real transmitter, not counted as a false positive. Probing runs even while `cad.auto` is off (dry-run), so this is the observation tool for picking a site-appropriate detPeak. See `ADAPTIVE_CAD.md`. Not available on SX127x boards (no hardware CAD). |
| `get lbt.stats` | *(ZephCore only)* Listen-before-talk outcomes, one line: `streak` how long LBT has been refusing every transmit right now and `max` the longest such run, `ref` refusals since the last transmit that got out after a clear CAD (counted only; the retry waits what was left of the backoff when the packet it heard began, or a random number of slots in the contention window, counted from the end of the reception the node was waiting for). Then per attempt: `clr` CAD clear and transmitted, `busy` CAD busy with its share of `clr`+`busy`, `rx` busy verdicts followed by a reception within one max-length packet (the busy was real; it undercounts, since a packet whose preamble was missed cannot be decoded), `err` driver errors, `gate` attempts refused before the driver (radio not ready, receiving, previous transmit still ending), `slot` the retry slot width (one CAD + 3 ms), `cad` the CAD length in symbols (4 by default), `ceil` sends made without LBT past `cad.ceiling`. A busy is not transmitted over; it is re-queued and retried after the reception it heard ends, with the rest of its backoff, until `cad.ceiling`. SX127x boards show `lbt:none` (no hardware CAD). Reset by `clear stats`. |
| `get extra.sf` | LR2021 side detectors: the extra spreading factors currently received alongside `sf`, comma-separated (bare, no `> ` prefix), or `No extra SF configured`. Reflects the saved prefs, not what the chip accepted — if the set became invalid after an `sf`/`bw` change it is reported here but was refused at boot (a `WRN` line says so). |
| `get adc.multiplier` | Battery voltage ADC calibration multiplier |
| `get bootloader.ver` | Bootloader version string |
| `get pm` | *(ZephCore only)* ESP32 light-sleep builds: `> on asleep P% sleeps S/E wake tT gG wW oO radioR btnB [win Ns]` (`off` when powersaving is off): powersaving state, share of uptime asleep, sleeps taken out of light-sleep entries, wake causes (RTC timer, GPIO, WiFi, other), sleeps that ended with the radio IRQ / user button active, and the console window left. Radio wakes should track the packets the node hears. WiFi wakes are the beacons an associated station (the uplink) wakes for: about ten a second on most access points, none without the uplink. Other builds: `Error: no light sleep on this build` |
| `get pwrmgt.support` | `> supported` on nRF52 (VBUS detection, boot voltage), else `> unsupported` — upstream's reply |
| `get pwrmgt.source` | nRF52: `> external` (VBUS present) or `> battery`; elsewhere `ERROR: Power management not supported` |
| `get pwrmgt.bootreason` | `> Reset: <cause>; Shutdown: <reason>`. The cause is this boot's hardware reset cause as labels (`PIN`, `SOFTWARE`, `BROWNOUT`, `POR`, `WATCHDOG`, `LOWPOWER` for a wake from System OFF, ...), followed by `(crash <K_ERR> in <thread>, pc 0x...)` when the previous run ended in a fatal error and rebooted — resolve the pc with `addr2line` against the same build. The shutdown reason is `User Request`, `Low Voltage` or `None` |
| `get pwrmgt.bootmv` | nRF52: battery voltage sampled at boot, `> <mV> mV` |
| `get public.key` | Node's public key as hex. **Not** USB-only — it is answerable over remote admin, matching Arduino MeshCore. A public key is broadcast in every advert, so there is nothing to gate. |
| `get prv.key` | *(USB only)* Node's private key as hex — the 128-char expanded form, the same one `set prv.key` takes |

---

## `set` — Write Configuration

Changes are persisted immediately unless noted. Some require a reboot.

*(ZephCore only)* **The literal `default` is accepted by every `set` that takes a number or an
on/off value**, and restores that setting to what a factory-fresh node boots
with — e.g. `set probe.interval default`, `set tx default`, `set cad.auto
default`. The values come from `initNodePrefs()` (`helpers/NodePrefs.h`), so the
keyword cannot drift from the real defaults. `set radio default` restores all
four radio parameters together, since they are one interop-critical set.

> [!NOTE]
> Before 1.17.4 these setters used `atoi()`/`atof()`, which turn any
> non-numeric text — `default` included — into `0`. On the knobs where `0` is
> itself legal and means "off" (`probe.interval`, `cad.busycap`, `flood.max`,
> `rxduty`) that silently disabled the feature and still answered `OK`.
> Unparseable input is now rejected with an error instead.

| Command | Constraints | Description |
|---------|-------------|-------------|
| `set name <name>` | No `[ ] \ : , ? *` | Set node name |
| `set repeat <on\|off>` | | Enable or disable packet forwarding. **Companion:** off-grid mode, the same as the display toggle ([OFFGRID.md](OFFGRID.md)), local only and applied at once. `on` moves the node to the nearest of 433.000 / 869.495 / 918.000 MHz and starts forwarding; `off` returns to the frequency it left. A node already on an off-grid frequency stays there both ways. BW, SF, CR and TX power are not touched; the frequency move resets the learned CAD offset. Replies `OK - repeat is now ON (869.495 MHz)`, or `Error: no off-grid frequency for this band` on a 2.4 GHz preset. `set radio` / `set freq` to any other frequency turns it off |
| `set radio <freq>,<bw>,<sf>,<cr>` | freq 150–2500, bw a LoRa bandwidth: 7.8, 10.4, 15.6, 20.8, 31.25, 41.7, 62.5, 125, 250 or 500 kHz (LR1110 boards start at 10.4, LR2021 boards at 31.25 and also take 203, 406, 812 and 1000, SX127x boards start at 62.5). Any other value is refused, sf 5–12, cr 5–8 | **Comma-separated**, not space-separated — spaces parse as a single argument and the command is rejected. Set radio params *(reboot required)*. If freq, bw or sf actually changed, this also performs a full `set cad.reset` and replies `OK - reboot to apply (CAD reset)` — the learned detPeak offset and its probe statistics belong to the old preset. The radio keeps running the old preset, at its learned offset, until the reboot; CAD adaptation is suspended in the meantime so it cannot re-dirty the reset. A cr-only change resets nothing. |
| `set freq <mhz>` | 150–2500 *(USB only)* | Set frequency alone *(reboot required)*. Same CAD reset as `set radio` when the frequency actually changes. On LR2021 boards a frequency at or above 1500 MHz also moves the radio to its 2.4 GHz front end — see the note below the table. |
| `set tx <dbm>` | −9 to board max (default 30) | Set TX power |
| `set lat <latitude>` | −90 to 90 | Set stored latitude. Anything that is not a number in range is refused |
| `set lon <longitude>` | −180 to 180 | Set stored longitude, likewise |
| `set dutycycle <pct>` | 10–100 | Set duty cycle percentage (converted to airtime factor internally as `(100/pct)-1`). The floor is 10%, not Arduino's 1%: the stored airtime factor is bounded to 0–9 on load, so a lower duty cycle would run until the next reboot and then silently become 10%. |
| `set af <value>` | float, 0–9 | Set raw airtime factor directly. Out-of-range values are rejected: the duty cycle is computed as `100/(af+1)`, so `af = -1` is a divide-by-zero and `af < -1` wraps negative. |
| `set txdelay <value>` | | Accepted for prefs compatibility — **ignored** (txdelay is adaptive) |
| `set rxdelay <value>` | | Accepted for prefs compatibility — **ignored** (rxdelay is adaptive) |
| `set direct.txdelay <value>` | | Accepted for prefs compatibility — **ignored** (direct.txdelay is adaptive) |
| `set flood.max <count>` | 0–64 | Maximum flood retransmit hops |
| `set flood.max.unscoped <count>` | 0–64 | Hop limit for un-scoped floods only, including transport floods with code `0` (default 64 = same as flood.max); scoped/transport floods still use flood.max |
| `set flood.max.advert <count>` | 0–64 | Hop limit for ADVERT floods only (default 8); curbs advert churn independent of flood.max |
| `set flood.advert.interval <hours>` | `0` (off) or 3–168 | How often the repeater floods its own advertisement. `0` disables periodic flood adverts. With `advert.interval` also `0` the repeater is hidden: it stops answering node discovery requests (`discover.neighbors`, the app's discover) as well. |
| `set advert.interval <mins>` | `0` (off) or min–240 | How often the repeater sends local (zero-hop) advertisements. `0` — the default — disables them. Stored halved (the pref holds minutes/2), so odd values round down. |
| `set advert.loc <none\|share\|prefs>` | default **prefs** | Location in adverts: `none` leaves it out, `share` sends the live GPS position, `prefs` the stored `lat`/`lon`. The same setting as `gps advert <policy>`, available on every board (upstream `bed72861`); `Error, invalid policy` for anything else. Persisted. |
| `set allow.read.only <on\|off>` | | *(room server only)* Allow or deny read-only client connections |
| `set guest.password <pwd>` | | Set guest access password. One equal to the admin or read-only password is refused: `Error, must differ from admin and ro passwords` |
| `set ro.password [<pwd>]` | default off | *(upstream 1.19)* Read-only password: a login with it gets the read-only role, kept in RAM only. No value clears it. One equal to the admin or guest password is refused: `Error, must differ from admin and guest passwords`. Saved as `ro_pass` in prefs.json. Used by the repeater; a room server stores it but does not check it, as upstream |
| `set owner.info <text>` | Use `\|` for newlines | Owner/contact information |
| `set int.thresh <value>` | 0–255 | Interference detection threshold |
| `set buzzer <0\|1\|2\|3>` | or `off` / `on` / `vibrate` / `sound` | *(Companion and room server; upstream's companion takes `on` / `off` only)* `0`/`off` silent, `1`/`on` sound + vibration, `2`/`vibrate` vibration only, `3`/`sound` sound only. Modes 2 and 3 need a vibration motor; without one the node replies `Error: no vibration motor on this board - use 0 or 1`. Applied live and persisted. On a companion also over the air from a contact with remote CLI permission, as upstream. Compiled out on repeater builds. |
| `set leds <on\|off\|1\|0>` | default **on** | *(ZephCore only)* Master switch for every LED on the node, applied live and persisted: heartbeat, unread-message and LoRa TX-activity LEDs, plus the message and shutdown flashes. Works on every role, including headless repeaters where the TX LED is the only one that ever lights. Does **not** cover the display backlight, which is a separate UI brightness setting. |
| `set leds.radio <tx\|rx\|all\|off>` | default **tx** | *(ZephCore only)* What the LoRa activity LED reacts to, applied live and persisted. `tx` lights it for the duration of each transmit (the behaviour before this setting existed), `rx` gives a 30 ms blink per valid packet received, `all` does both, `off` keeps it dark. Sits **below** `set leds`: the master switch off keeps it dark whatever this says. Only boards defining a `lora-tx-led` or `lora-tx-pwm-led` alias have this LED; elsewhere the value is stored but does nothing, and the reply says so. |
| `set leds.hb <hb\|unread\|all\|off>` | default **all** | *(ZephCore only)* What the heartbeat LED reacts to, applied live and persisted. `all` is the 4 s liveness tick that widens from 20 ms to 200 ms while messages are unread (the behaviour before this setting existed), `hb` never widens, `unread` stays dark until there are unread messages, `off` keeps it dark. The immediate flash on a received message (button-UI companions, while no app is connected) follows the same setting: it fires in `all` and `unread` only, so `hb` and `off` stay silent on messages. The shutdown flash is not affected by this setting. Also sits below `set leds`. See the LED-topology notes below for what this does on single-LED boards. |
| `set leds.brightness <0-100>` | default **100** (**10** on `sensecap_solar`) | *(ZephCore only)* Brightness of a PWM-capable heartbeat/activity LED, applied live and persisted, `%` suffix accepted. Only boards defining a `heartbeat-pwm-led` or `lora-tx-pwm-led` alias have a dimmable LED; elsewhere the value is stored but has no effect. The default applies only to a node with no saved value; a board picks its own with `CONFIG_ZEPHCORE_LED_DEFAULT_BRIGHTNESS`. Also sits below `set leds`. |
| `set agc.reset.interval <ms>` | Accepted, ignored | Removed — replies `Removed - AGC reset not needed`. The prefs byte is still read and written so the on-flash layout stays byte-exact, but nothing acts on it. |
| `set multi.acks <0\|1>` | | Enable extra ACK transmits |
| `set path.hash.mode <mode>` | 0, 1, or 2 | Path hashing algorithm |
| `set loop.detect <mode>` | `off`, `minimal`, `moderate`, `strict` | Loop detection sensitivity |
| `set twin.guard <on\|off\|default>` | default **on** | *(ZephCore only, repeater and forwarder)* Do not forward a damaged copy of a flood this repeater already forwarded: same type and length as a payload forwarded in the last 60 s, 1-24 bits different, and that payload heard at least twice from other repeaters. The LoRa CRC lets some errors in a packet's last two bytes through, and each such copy would otherwise flood the whole mesh as a new packet. Encrypted packet types only (messages, channel messages, requests, responses, logins, path returns). Applies at once; saved in `prefs.json` |
| `set lowbatt <on\|off\|default>` | default **off** | *(ZephCore only, repeater, room server, sensor, forwarder)* Low-battery mode. Below the eco limit the node goes into eco: GPS, LEDs, Radiacode reads and repeating off, saved settings untouched, remote admin still works. Below the sleep limit it hibernates: it reboots and waits with the radio off, reading the battery every 10 minutes, and does not answer over LoRa. At the resume limit it is back to normal. Three readings in a row, at least 30 s apart, make a change; a node booting below the sleep limit hibernates at once. Not while externally powered (nRF52 only; elsewhere an open USB CDC console counts, and it also ends hibernation). The node never wakes just for the check. `Error: this board has no battery reading` where there is none |
| `set lowbatt.mv <eco> <sleep> <resume>` / `set lowbatt.mv default` | default **3300 3200 3600** | *(same roles)* The three limits in mV, 2100-4200, with sleep < eco < resume. The defaults suit a Li-ion cell; set your own for LiFePO4 or LTO |
| `set eco <on\|off\|default>` | default **off** | *(same roles)* Eco by hand, whether `lowbatt` is on or off; saved. It ends by itself once the battery reaches the resume limit. Set on a battery already above it, it ends after the battery has dropped below the limit and come back. `off` does not end an eco the low battery started: `OK - eco stays on: low battery` |
| `set rad <on\|off\|default>` / `set rad duty <period>` | default **off** / **3600** | *(ZephCore only, `radiacode.conf` builds)* Radiacode reads and their period: see [Radiacode](#radiacode-zephcore-only-repeater-and-room-server-with-boardscommonradiacodeconf) |
| `set radio.rxgain <0\|1\|on\|off>` | | RX gain boost, applied live. Replies `Error: unsupported` on radios without RX boost (SX127x); the pref is still saved. |
| `set radio.fem.rxgain <0\|1\|on\|off>` | default **1** | Routes receive through the external FEM's LNA (`1`) or around it via the FEM's bypass path (`0`), applied live. Sensitivity for battery life — `0` costs roughly 17 dB and saves the LNA's supply current. Transmit, and the driver's idle/sleep gating of the FEM, are unaffected either way. Supported only where the FEM's receive path is software-selectable and that select line is wired to the radio node as `lna-bypass-gpios` — today the KCT8103L boards, `heltec_t096`, `heltec_wireless_tracker_v2`, `heltec_wifi_lora32_v43` and `heltec_wifi_lora32_v4_r8`. Every other board reports `Error: unsupported`: `heltec_wifi_lora32_v4`'s GC1109 has no receive-path select (its CPS is don't-care in RX, same as MeshCore); `station_g2`, `gat562_30s`, `ikoka_nano_30dbm` and `promicro_sx1262` have only the DIO2/TXEN/RXEN transmit-receive switch; `rak3401_1watt`'s SKY66122 is enabled by a standalone always-on regulator outside the radio node; and non-SX126x radios (LR1110, LR2021, SX127x) never implement it. The pref is still saved when unsupported. **Do not expect the FEM's chip-enable to be the knob** — deasserting `antenna-enable-gpios` in RX shuts the part down and takes the through path with it (~69 dB measured on a V4.3), which is what 1.17.2 did before this moved to `lna-bypass-gpios`. |
| `set rxduty <0\|1\|on\|off>` | | *(ZephCore only)* RX duty cycle mode *(reboot required)*. Window timing auto-sized per SF/BW/preamble from the SX126x datasheet constraints (boot log line `rxduty:` shows the result). Zero-loss guarantee assumes senders on preamble-32 firmware (current MeshCore at SF≤8); legacy preamble-16 senders are only caught ~50% worst-phase — keep off until the local mesh has converted. Presets with 16-symbol preambles (SF≥9) fall back to continuous RX automatically. |
| `set display.rotate <0\|1\|on\|off>` | default **0** | *(ZephCore only)* Rotate the display 180 degrees, for cases and upgrade kits that mount the screen upside down (e.g. the Meshnology N37E for the Wio Tracker L1). Applied live — the driver flips the panel's `SEGMENT_MAP` and `COM_OUTPUT_SCAN`, two bytes on the wire, and the next frame comes out rotated with no redraw and no per-frame cost. **Only full-height SSD1306 and SH1106 panels support this** (`rak4631`, `gat562_30s`, `heltec_wifi_lora32_v4`/`v43`/`v4_r8`, `lilygo_t3s3`, `station_g2`, `wio_tracker_l1`); every other panel replies `Error: this panel cannot rotate` and the pref is **not** saved, so a stored value can never disagree with what the screen shows. `lilygo_timpulse_plus` is excluded despite being an SSD1306: its 64x32 glass is windowed into a 128x64 controller at `page-offset 4`, and the COM-scan reversal flips the controller's whole range, which would move the image off the bonded region. E-paper (SSD16xx) is excluded on purpose: its driver accepts a 180-degree orientation but implements it by flipping the RAM entry mode only, which reverses byte order without reversing bit order inside each byte — it would report success and render wrong. |
| `set input.rotate <0\|1\|on\|off>` | default **0** | *(ZephCore only)* Swap the joystick/D-pad axes — up/down and left/right — to match an upside-down mount. Applied live. Deliberately **separate** from `display.rotate`: a case can flip the screen without moving the stick, and boards whose panel cannot rotate can still need the axis swap. Works on every board with directional input, in both the joystick UI and the button UI (where it swaps page-prev/page-next). Non-directional keys, tap codes and long-press gestures are unaffected. |
| `set tz.offset <-12..14>` | default **0** (UTC) | Offset from UTC in hours, applied when formatting the **on-device clock display** — the top bar, the status page (companion and server roles) the joystick message times and the joystick System -> Time screen, which show e.g. `UTC+2`, `UTC-3:30` or `UTC+5:45` instead of `UTC` (`UTC+1245` for the two-digit-hour zones +10:30 and +12:45/+13:45, to fit 8 characters). Decimal hours in quarter-hour steps, as upstream MeshCore 1.18+ (`5.5` = +5:30, `5.75` = +5:45, `-9.5` = -9:30); any other fraction is refused (`Error: offset must be whole quarter hours`), where upstream stores it as given. The reply and `get tz.offset` print the stored value exactly (`OK - tz.offset=5.75`; upstream prints one decimal, so `5.8`). Accepts `default`. **Display only, by design.** The RTC itself, `clock`, `clock sync` and `time <epoch>` all stay UTC: they round-trip with each other, apps parse them, and an offset that reached the clock would read as a jump to every timestamp consumer on the node (advert timestamps, the ACL's monotonic `sender_timestamp` gate, MeshTimeSync) — a backward clock silently mutes a node on the mesh. Accepted on headless nodes, where it is simply inert. |
| `set adc.multiplier <mult>` | `0` (use board default) or 100–30000 | Battery voltage ADC calibration multiplier, set directly. Rejects non-numeric input, NaN/inf and negatives. |
| `set adc.multiplier target <mv>` | 3000–4400 mV | *(ZephCore only)* Calibrate against a voltage you measured with a multimeter: rescales the current multiplier so the ADC reads `<mv>`. Replies with the old and new multiplier plus the before/after reading. `Error: no ADC reading on this board` if the board has no battery ADC. |
| `set adc.multiplier full` | board must be fully charged | *(ZephCore only)* Same calibration, but against the board's battery-curve 100% point instead of a hand-measured value. Only meaningful on a full charge. |
| `set meshtimesync <on\|off>` | default **off** | *(ZephCore only)* Mesh time sync: automatically correct this node's clock from the consensus of Ed25519-signed advert timestamps heard on the mesh. Steps at most ±1 h per step, one step per 6 h; abstains without a quorum (default 6) of tenured agreeing senders; never overrides a clock set in the last 7 days, whether from GPS (re-armed on every fix) or a manual set. See `MESHTIMESYNC.md`. |
| `set cad.auto <on\|off>` | default **on** | *(ZephCore only)* Adaptive CAD: let the staircase controller move the operating detPeak offset based on probe statistics. On by default (repeaters and companions); at the default 15 s probe interval it responds to environment change in ~1–2 h. Turn off to observe/hand-tune via `get cad.stats` + `set cad.offset`. See `ADAPTIVE_CAD.md`. |
| `set cad.offset <n>` | −8 to 12, default 0 | *(ZephCore only)* Operating detPeak offset from the chip family's base for the current SF, bandwidth and CAD symbol count (Semtech LoRa Basics Modem reference tables; SX126x ~18–34, LR11xx ~50–85, LR20xx its own symbol-indexed table). Negative = more sensitive LBT (catches weaker signals, risks false busy), positive = less sensitive. Wide range so dense hilltops / quiet valleys can settle far from base. The per-family absolute clamp in the driver (SX126x 12–48, LR11xx 40–100, LR20xx 48–90) is a firmware guardrail against a CAD that never/always fires, not a chip limit (`cadDetPeak` is a full `uint8_t`); the driver reports it so the controller narrows this range to match rather than exploring offsets that collapse onto one peak. Applied live; the auto staircase may move it later if `cad.auto` is on. |
| `set probe.interval <sec>` | 0 (off) or 10–255, default **15** | *(ZephCore only)* Seconds between periodic radio measurements. ONE reading serves both: the noise-floor RSSI sample (median of 8) and the CAD calibration probe, which consumes that same reading rather than measuring separately — so this is also the noise-floor sampling rate, and it sets how often an idle repeater wakes. Default 15 s → ~1–2 h CAD staircase response; the floor EMA warms up over 8 samples (~2 min) and its unguarded bypass runs every 16th (~4 min). Longer = fewer wakes, slower to track a changing RF environment. 0 disables CAD probing entirely (also freezes auto adaptation); the floor sampler then falls back to its build-time default. |
| `set cad.busycap <pct>` | 0 (off) or 10–90, default **15** | *(ZephCore only)* Faint-tolerance / airtime cap: the max percentage of **quiet-moment probes** that may trip on a faint signal before the staircase backs off to a less sensitive detPeak. Not a percentage of TX attempts — probes are prefiltered to quiet moments, so strong traffic never enters the statistic. On a congested hilltop most busy verdicts are distant traffic won on capture anyway, so deferring for all of it starves the node's own airtime. Self-targeting: a quiet node's busy rate never reaches the cap. Shown as `bc:` in `get cad.stats`. 0 disables the cap (pure knee-seeking). |
| `set cad.ceiling <sec>` | 5-59, default **15** | *(ZephCore only)* Listen-before-talk escape hatch. A packet still held back this many seconds after the channel check first found the channel busy is sent without the check. A packet being received at that moment still holds it back, for at most that packet. The duty-cycle limit still applies. Applies at once. Counted as `ceil` in `get lbt.stats`. |
| `set cad.reset` | | *(ZephCore only)* Full CAD reset: clears the accumulated per-level probe statistics **and** returns the operating detPeak offset to the family base (`cad.offset` = 0), applying it to the radio live and persisting it. Use after a change to the base tables, or to undo a staircase that has walked somewhere unhelpful. Before 1.17.4 this cleared only the statistics, leaving the node to re-converge *from* the walked offset with no evidence for why it was there. `set radio`, `set freq` and the companion app's set-radio-params now run this automatically when they move freq, bandwidth or SF, so it is only needed by hand after a firmware base-table change. |
| `set extra.sf <sf> [sf] [sf]` | up to 3 SFs, `0`/`off` clears | **LR2021 only** (`Error: unsupported` elsewhere) — LoRa *side detectors*: demodulate up to three extra spreading factors concurrently with `sf`, on the same bandwidth, so one repeater can serve several SF communities. Which SF a packet arrived on is a chip-side readout, not a guess. Chip constraints, enforced in the driver and reported as `Error: unsupported or invalid extra SF config`: every extra SF must be **greater** than `sf`, all distinct, highest−lowest ≤ 4, and at BW ≥ 500 kHz at most 2 (only 1 when `sf` ≥ 10). **Receive only, and the bridge it creates is one-way.** TX always uses the single configured `sf`, and all detectors share one bandwidth, so this is multi-SF, not multi-channel. A node with `sf 7` + `extra.sf 8` hears SF8 traffic and *does* forward it — but the forward goes out at SF7, so traffic moves SF8 -> SF7 only and nothing comes back. An SF8 node's direct messages are delivered while its ACKs never arrive, so it retries to its limit every time; adverts and one-way flood traffic propagate fine. Because every extra SF must be **greater** than `sf`, the main SF is always the lowest in the set and TX always uses it — so the bridge direction is fixed at high-SF-in / low-SF-out and **cannot be reversed**. Two nodes back to back both point the same way; there is no configuration that carries SF7 -> SF8. Treat it as a collector for slower-SF stragglers, not as a link between two SF islands. Applied live and restored on every RX entry. **Interaction with CAD:** the chip's SF constraint for CAD is the inverse of the one for RX, so the driver switches side detectors off for each LBT CAD and back on when RX re-arms — two extra SPI commands per TX, no configuration required. Persisted; a set that no longer fits after an `sf`/`bw` change is refused at boot and logged. |
| `set prv.key <hex>` | **128-char hex** (64-byte expanded Ed25519 key) | Replace private key; derive new identity *(reboot to apply)*. The length must be exact — `fromHex` rejects anything else with `Error, bad key`. `get prv.key` returns the same 128-char form. Not USB-gated. |

> **2.4 GHz and the wide bandwidths — LR2021 only.** The LR2021 has a second RF path covering 1.9–2.5 GHz, and the driver picks the band automatically from the frequency: at or above **1500 MHz** it selects the high-band power amplifier, the high-band receive path and high-band front-end calibration (the same split Semtech's own reference BSP uses). Below that nothing changes.
>
> Transmit power is clamped to the active band's ceiling — **+22 dBm sub-GHz, +12 dBm on 2.4 GHz** — so a node carrying `set tx 22` into the 2.4 GHz band transmits at 12 while `get tx` still reports what you asked for.
>
> Bandwidths above 500 kHz (**203, 406, 812, 1000 kHz**, accepted as either the round number or the exact one) are the ordinary 2.4 GHz LoRa steps and exist only on this chip. The CLI refuses them on every other radio, because those drivers silently fall back to 125 kHz for a bandwidth they do not implement — which would put the node on a channel width it never reported.
>
> **Both ends must be on the same band.** This is a separate network, not a bridge to sub-GHz, and range is far shorter at equal power. On a board with two antenna ports (the LR2021 LoRa Plus EVK) the 2.4 GHz signal leaves the **HF** socket, so that antenna has to be connected.

---

## Notes

- **LED topology differs by board, and it changes what `leds.radio` / `leds.hb` can do.** DT aliases
  decide it: `lora-tx-led` or `lora-tx-pwm-led` drives the radio activity LED, and `led0` (falling back
  to `led1`) drives the heartbeat. Of the 45 boards in tree:
  - **Separate pins (6)** — `rak4631`, `sensecap_solar`, `thinknode_m1`, `thinknode_m6`, `lilygo_techo`,
    `xiao_nrf52840`. Both settings are fully independent. `xiao_nrf52840` has three LEDs: blue heartbeat,
    green unread, red radio.
  - **One shared pin (9)** — `heltec_t114`, `heltec_t096`, `heltec_t1`, `heltec_wireless_tracker_v2`, `ttgo_tbeam`,
    `gat562_30s`, `rak3401_1watt`, `rak_wismesh_tag`, `lilygo_timpulse_plus`. Here `lora-tx-led` **is** the
    heartbeat pin, so both settings drive one LED. Radio activity takes priority and the heartbeat yields
    while the radio holds the pin, so a transmit is never blanked mid-packet by the heartbeat's off-timer
    (and vice versa). Use `set leds.hb off` for an unambiguous radio indicator. `heltec_t096` and
    `heltec_wireless_tracker_v2` also alias the same LED to `heartbeat-pwm-led`/`lora-tx-pwm-led`, so it is
    dimmable with `leds.brightness`.
  - **One shared PWM-only pin (1)**: `heltec_wifi_lora32_v43` has no plain `lora-tx-led`, only
    `lora-tx-pwm-led` aliased to the same PWM LED as the heartbeat: a radio LED that exists only through
    the PWM path, dimmable with `leds.brightness` like the boards above. On ESP32, a board in either PWM
    category must not configure that pin as plain GPIO in `main()`, or the GPIO matrix takes the pin back
    from the LEDC peripheral and the PWM output goes dark; `src/server_main_common.cpp` and
    `app/main_observer.cpp` skip it automatically (`CONFIG_ZEPHCORE_LED_PWM`) whenever a PWM LED alias
    is present.
  - **No radio LED (28)**: including `wio_tracker_l1`, `t1000_e`, `meshtracker_x1`, Heltec V3/V4 and
    both ProMicros. `set leds.radio` is accepted and stored (so the setting survives onto a board that does
    have the LED) but does nothing; the reply says `(no radio LED on this board)`.
  - **No heartbeat LED (1)** — `lilygo_t3s3` has `lora-tx-led` but neither `led0` nor `led1`, so `set leds.hb`
    is stored and inert, and says so.
- **`unread` needs two things the board may not have.** The second LED lights only where `led0` **and** `led1`
  both exist **and** the build is not a repeater; elsewhere unread indication degrades to the heartbeat pulse
  widening from 20 ms to 200 ms on the single LED. More importantly the unread count comes from the
  **button UI only** — the joystick UI and every repeater/observer report 0 permanently. On those,
  `leds.hb all` behaves identically to `hb`, and `leds.hb unread` leaves the LED **dark forever**.
- **`set leds off` still wins.** Both `leds.radio` and `leds.hb` sit below the master switch; with `leds off`
  the node stays dark whatever they say, shutdown flash included. All three are applied live and persisted.
  For a node that is dark in use but still blinks three times at power-off (buzzer muted), use
  `set leds on` with `set leds.hb off` (and `set leds.radio off` where the board has a radio LED).
- **USB-only commands** — `get acl`, `get prv.key`, `set freq`, `log` (dump), `stats-packets`, `stats-radio`, `stats-core`, `erase` — are blocked when the command arrives over the mesh (remote admin). These are the only ones gated on `sender_timestamp == 0`; `get public.key` and `set prv.key` are **not** among them.
- **Adaptive contention window** — `txdelay`, `rxdelay`, and `direct.txdelay` are accepted and stored for Arduino prefs compatibility but have no effect. Use `get txdelay` to see the contention estimate and the current slot window. `get/set backoff.multiplier` were removed in 1.18.3 together with the per-copy delay they tuned.
- **Region load mode** — after `region load`, every line received is parsed as a region entry until a blank line is sent. The loaded map is only committed to the live region tree at that point; use `region save` to persist it. Region rows must be indented by at least one space, so an **unindented line that starts with a name character aborts the mode and is executed as a normal command** — the escape hatch if a `region load` is started by accident or a client dies mid-transfer. An abort discards the partial map, leaving the live region tree untouched. The exported wildcard header line `*` stays unindented and is ignored as before, so pasting the output of `region` still loads cleanly.
- **Reboot delay** — `start dfu`, `start ota` (nRF52 BLE-DFU path only), `start gdfu`, `start gdfu.proxy`, `reboot`, `poweroff`, `clkreboot` and `erase` defer the reset by **2 seconds** so the reply can be transmitted over LoRa first. On a companion the handler then keeps deferring in 20 ms steps until the BLE/USB transport has drained, up to a further 3 s grace. On ESP32 `start ota` starts the WiFi OTA server or opens the BLE OTA window and does **not** reboot; the reboot comes from the upload client.
