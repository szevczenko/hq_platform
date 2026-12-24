# Escape-room ESP bench checklist

> **HUMAN FOLLOW-UP — NOT RUN.** This is a manual procedure for an operator with
> physical boards, CAN transceivers, and an MQTT broker. It is not executed by the
> automated build or test suites, and this checklist is not evidence that the
> hardware tests have passed.

References: `examples/escape_room/README.md`, `docs/CAN.md`, and
`contracts/mqtt.asyncapi.yaml`.

## Run record

Complete one record per run. Use **PASS**, **FAIL**, or **NOT RUN** for every step;
explain every FAIL or NOT RUN in the notes.

| Field | Value |
| --- | --- |
| Operator / date | |
| Git revision / ESP-IDF version | |
| Broker address and authentication mode | |
| CAN node board, target, serial port | |
| Wi-Fi node board, target, serial port | |
| Gateway board, target, serial port | |
| Gateway device ID (`gw-<12 MAC hex digits>`) | |
| Wi-Fi node device ID (`node-<12 MAC hex digits>`) | |
| CAN child device ID (`node-<8 serial hex digits>`) | |
| CAN TX/RX GPIOs and transceiver part numbers | |
| Gateway `CONFIG_ER_GATEWAY_GM_TIMEOUT_MS` | |
| Node/gateway heartbeat timeouts | |
| Overall result / notes / evidence location | |

Use low-voltage bench loads or a meter on the outputs; do not connect the GPIOs
directly to mains-powered locks, lights, or other equipment. Check the board
schematic and override conflicting default GPIOs before flashing.

## 1. Prepare the bench

- [ ] **1.1** Confirm an ESP-IDF environment, three suitable boards, a broker
  reachable from their Wi-Fi network, and `mosquitto_pub`/`mosquitto_sub` on the
  operator workstation.
- [ ] **1.2** For the heartbeat-loss step, configure the gateway after
  `idf.py set-target` and before `idf.py build` with
  `CONFIG_ER_GATEWAY_GM_TIMEOUT_MS=3000` (or another recorded non-zero value).
  The default value `0` makes the gateway its own game master, so stopping MQTT
  heartbeats does **not** stop its CAN heartbeat; in that configuration mark
  section 7 NOT RUN rather than claiming a pass.
- [ ] **1.3** Record the configured heartbeat timeouts. The supplied defaults are
  3000 ms for the nodes and gateway, with site `site1` and room `room1`.

## 2. Flash the three images

Flash each image to its assigned board from the repository root (replace the
placeholders with the values from the run record):

| Step | Image and project | Profile | Supported targets | Result |
| --- | --- | --- | --- | --- |
| 2.1 | CAN node — `examples/escape_room/esp/node` | `defconfig/escape_room_node_esp.defconfig` | esp32, esp32s3, esp32c6 | |
| 2.2 | Direct Wi-Fi node — `examples/escape_room/esp/mqtt_node` | `defconfig/escape_room_node_mqtt_esp.defconfig` | esp32, esp32s3, esp32c6 | |
| 2.3 | Gateway — `examples/escape_room/esp/gateway` | `defconfig/escape_room_gateway_esp.defconfig` | esp32, esp32s3 | |

```bash
. "$IDF_PATH/export.sh"
cd examples/escape_room/esp/<project>
idf.py set-target <target>
idf.py build
idf.py -p <serial-port> flash monitor
```

- [ ] **2.4** CAN node boots and reports its node ID, eight-digit serial, and TWAI
  pins in the `er-node:` serial log. Record the serial; it determines the child
  device ID.
- [ ] **2.5** Direct Wi-Fi node boots and reports `node-<12 MAC hex digits>` in the
  `er-mqtt-node:` serial log.
- [ ] **2.6** Gateway boots and reports `gw-<12 MAC hex digits>`, its TWAI pins,
  and `game master: MQTT` when the non-zero forwarding timeout is configured.

## 3. Wire and start CAN

Power the CAN node and gateway off before changing wiring. The defaults below
come from their defconfigs; use the actual configured pins if they were changed.

- [ ] **3.1** Connect each board through a suitable 3.3 V CAN transceiver, never
  directly from TWAI pins to the bus:

  | Board signal | Transceiver signal |
  | --- | --- |
  | GPIO5 / `CONFIG_HQ_HAL_CAN_TWAI_TX_GPIO=5` | TXD |
  | GPIO4 / `CONFIG_HQ_HAL_CAN_TWAI_RX_GPIO=4` | RXD |
  | 3V3 and GND | Transceiver supply and common ground |

- [ ] **3.2** Connect CANH to CANH and CANL to CANL between the two transceivers.
  Fit one 120 ohm terminator at each physical end of the bus (two total), and
  verify that both boards share ground. Both images default to 500 kbit/s; record
  any override and use the same bitrate on both boards.
- [ ] **3.3** Power on the CAN node, then the gateway. `can status 0` on each
  board must not report bus-off or growing error counters. Successful discovery
  in section 5 is the end-to-end wiring check.

The direct Wi-Fi node does not connect to CAN.

## 4. Configure Wi-Fi and MQTT

On **both** the gateway and direct Wi-Fi node, use the serial `hq>` prompt:

```text
wifi --connect <ssid> --password <password>
mqtt --set-address mqtt://<broker-address>:1883
mqtt --save
```

If the broker requires per-device authentication, also run `mqtt --set-user
<that-board's-device-id>`, `mqtt --set-pass <password>`, and `mqtt --save`.
Otherwise leave the username and password empty. Do not record passwords in this
checklist or attach them to the evidence.

- [ ] **4.1** Both boards join Wi-Fi and connect to the broker; their serial logs
  advance beyond the waiting-for-Wi-Fi/waiting-for-`mqtt.json` messages.
- [ ] **4.2** Reboot both boards and confirm that the stored configuration is
  reused without re-entering it.

## 5. Discover devices in the broker

Start this subscriber **after** the boards have been running, so the initial
messages demonstrate retained discovery data:

```bash
mosquitto_sub -h <broker-address> -v -t 'hq/v1/site1/#'
```

- [ ] **5.1** Observe retained `meta`, `availability`, and `state` topics for the
  gateway ID recorded above. `meta` identifies `er_gateway`, availability is
  `online`, and state contains its RFID, two inputs, and two outputs.
- [ ] **5.2** Observe the same three retained topics for CAN child
  `node-<8 serial hex digits>` (lower-case hex). Its `meta` identifies
  `er_multi_io`; availability is `online`; state contains four outputs and four
  inputs. This proves CAN identification, NMT start, initial SDO reads, and MQTT
  child publication.
- [ ] **5.3** Observe the same three retained topics for the direct Wi-Fi node
  `node-<12 MAC hex digits>`. Its `meta` identifies `er_multi_io`, availability
  is `online`, and state contains four outputs and four inputs.
- [ ] **5.4** Save the subscriber output and map each observed topic to the
  physical board in the run record.

## 6. Send commands

Set shell variables to the IDs recorded above, then subscribe to command results
in a separate terminal:

```bash
BROKER='<broker-address>'
GATEWAY_ID='gw-<12-mac-hex-digits>'
CAN_CHILD='node-<8-serial-hex-digits>'
WIFI_NODE='node-<12-mac-hex-digits>'

mosquitto_sub -h "$BROKER" -v -t 'hq/v1/site1/+/cmd/+/res'
```

Set CAN child output 1 on. Use fresh `command_id` and `corr_id` values for every
new command; reusing an ID intentionally requests the idempotent cached result.

```bash
NOW=$(date +%s%3N)
mosquitto_pub -h "$BROKER" -q 1 \
  -t "hq/v1/site1/${CAN_CHILD}/cmd/out1.set" \
  -m "{\"v\":1,\"ts\":${NOW},\"command_id\":\"bench-out1-on-1\",\"corr_id\":\"bench-out1-on-1\",\"expires_at\":$((NOW + 60000)),\"params\":{\"on\":true,\"level\":80}}"
```

- [ ] **6.1** The result on `.../cmd/out1.set/res` has `ok:true` and the matching
  `corr_id`; the physical output turns on; the child's retained state reports
  `out1.on:true` and `out1.level:80`.
- [ ] **6.2** Send `out1.set` with `{"on":false,"level":0}` and fresh IDs. The
  result is successful, the physical output turns off, and published state
  follows.
- [ ] **6.3** Repeat an on/off `out1.set` command against `WIFI_NODE` with fresh
  IDs. The direct MQTT image returns successful results, drives its output, and
  publishes the corresponding state.

## 7. Lose the game-controller heartbeat

This section requires the non-zero gateway forwarding timeout from step 1.2.
Start a one-heartbeat-per-second publisher in a dedicated terminal:

```bash
SEQ=1
while true; do
  NOW=$(date +%s%3N)
  mosquitto_pub -h "$BROKER" -t 'hq/v1/site1/room1/gm/heartbeat' \
    -m "{\"v\":1,\"ts\":${NOW},\"seq\":${SEQ}}"
  SEQ=$((SEQ + 1))
  sleep 1
done
```

Leave the publisher running and use another terminal to activate the game:

```bash
NOW=$(date +%s%3N)
mosquitto_pub -h "$BROKER" -q 1 \
  -t "hq/v1/site1/${GATEWAY_ID}/cmd/game" \
  -m "{\"v\":1,\"ts\":${NOW},\"command_id\":\"bench-game-on-1\",\"corr_id\":\"bench-game-on-1\",\"expires_at\":$((NOW + 60000)),\"params\":{\"active\":true}}"
```

- [ ] **7.1** The `game` result has `ok:true` and the matching `corr_id`; the
  gateway replicates game-active to the CAN child.
- [ ] **7.2** Turn the CAN child's `out1` on and observe it for longer than the
  configured timeout while heartbeats continue. It must remain on and the gateway
  state must remain `failsafe:false`; the gateway forwards the CAN game-master
  heartbeat (`0x764`) only while the MQTT heartbeat is fresh.
- [ ] **7.3** Stop the heartbeat publisher with Ctrl-C and wait longer than both
  the gateway forwarding timeout and node heartbeat timeout. Expect the gateway
  state document to report `failsafe:true` and the child's `out1.on` to become
  `false` because its default failsafe parameter is `off`; the physical output is
  de-energised. Child MQTT state carries entity TPDOs, not a device-wide
  failsafe flag, so use its output state and the physical output for this check.
  Child availability remains `online`: heartbeat fail-safe and CAN node
  availability are independent.
- [ ] **7.4** Save the heartbeat publisher log, command results, state transitions,
  serial logs, and measured output state. Power-cycle the boards before another
  run so the latched fail-safe state cannot contaminate the next result.

## Result and follow-up

| Section | Result | Evidence / failure notes |
| --- | --- | --- |
| 1–2. Prepare and flash three images | | |
| 3. CAN wiring | | |
| 4. Wi-Fi and MQTT configuration | | |
| 5. Broker discovery | | |
| 6. Commands | | |
| 7. Heartbeat loss | | |

Attach full serial logs, broker subscriber output, the exact sdkconfig changes,
and photographs or meter readings of the CAN wiring and output states. Any FAIL
requires a human follow-up describing the step, expected versus actual behavior,
board/target/image revisions, and evidence; do not mark the run as passed.
