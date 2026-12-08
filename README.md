# SmartBoard: ESP32 controller for a behavioral home-cage

A custom **ESP32 controller board** for a two-bottle preference experiment in mice. It identifies each animal by RFID, detects licks on two drinking spouts, delivers precise fluid doses through solenoid valves, and logs every event with a real-time timestamp to a microSD card for later analysis.

I designed it **from a list of requirements alone**: component selection, schematic, PCB layout, hand-soldering, and all of the firmware. Built during my internship at the **Nencki Institute of Experimental Biology**, Polish Academy of Sciences (PAN), Warsaw.

| Assembled board | With valves, RFID reader and sensors connected |
|---|---|
| ![Close-up of the assembled SmartBoard](docs/img/board-closeup.jpg) | ![SmartBoard with peripherals connected](docs/img/board-peripherals.jpg) |

---

## The problem

The experiment needed a controller that could run unattended next to the cage and produce data that could be trusted. I received a list of requirements and nothing else:

- **Tell the mice apart:** every event must be assigned to a specific animal
- **Detect drinking:** register each lick on two separate spouts
- **Deliver two fluids:** release a small, repeatable dose after each lick
- **Accurate timestamps:** each event needs real wall-clock time, kept across power loss
- **Store everything:** write every event to a file that others can analyse later
- **Nose-poke input:** an IR beam-break sensor (provided on the board; later dropped when the experiment plan changed)

## The solution

| Requirement | Solution | Interface | ESP32 pins | Connector |
|---|---|---|---|---|
| Identify animals | ID-20LA 125 kHz RFID reader | UART2, 9600 baud | 16 (RX) | 3-pin, on a separate adapter board |
| Detect licks | MPR121 capacitive touch breakout | I²C + IRQ | 21 (SDA), 22 (SCL), 4 (IRQ) | 5.0 mm screw terminal for 2 electrodes |
| Deliver fluids | 2× solenoid valve, 12 V | IRL540N low-side switch + flyback diode | 25 (valve 1), 26 (valve 2) | 2-pin JST-style |
| Timestamps | Adafruit PCF8523 RTC breakout with coin cell | I²C | 21, 22 (shared bus) | plugs into header |
| Data storage | microSD card module | SPI | 18 (SCK), 19 (MISO), 23 (MOSI), 5 (CS) | plugs into header |
| Nose-poke (reserved) | IR beam-break sensor input, 10 kΩ pull-up | digital in | 33 | 3-pin + 2-pin power |
| Host link | ESP32 DevKit micro-USB | USB serial, 115200 baud | – | micro-USB |
| Power | 12 V wall adapter → LM2596 buck module → 5 V → ESP32 on-board LDO → 3.3 V | – | – | DC barrel jack |

📄 Full schematic: [`hardware/schematic.pdf`](hardware/schematic.pdf) · BOM: [`hardware/bom.csv`](hardware/bom.csv)

## Key design decisions

- **ESP32 instead of an Arduino Mega.** It is cheaper, has far more processing power, two cores with FreeRTOS, and built-in WiFi. A DevKit module is also much smaller, which made it easier to fit everything on a custom PCB.
- **Off-the-shelf modules on headers.** The ESP32, MPR121, RTC, microSD reader and buck converter are all ready-made breakout boards plugged into female headers. Each one is known to work on its own, and a faulty module can be swapped in seconds without touching a soldering iron. This matters for a rig that is meant to run for long sessions.
- **One 12 V input.** A wall adapter feeds the valves directly. An LM2596 buck module makes the 5 V rail for the ESP32 and the SD module, and the ESP32's own LDO supplies 3.3 V to the sensors.
- **A logic-level MOSFET on every valve.** Each solenoid is switched by an IRL540N, which turns fully on from the ESP32's 3.3 V gate signal. Every gate has a 220 Ω series resistor and a 10 kΩ pull-down, so the valves stay closed while the ESP32 boots or resets. A flyback diode across each coil absorbs the inductive kick at turn-off.
- **Two boards for the price of one.** The small adapter board for the ID-20LA reader is laid out on the same PCB as the main board and broken off after manufacturing. I paid for one board and got two. The reader can then be mounted at the cage, away from the main board, on a short 3-wire cable.
- **Through-hole only.** Every part is THT, so the whole board could be hand-soldered and repaired without special tools.
- **First revision worked.** The PCB worked as designed on the first order, with no cut traces or bodge wires.

## Iterations along the way

**Peristaltic pumps → solenoid valves.** The first approach used peristaltic pumps for dosing. Without dedicated drivers, and because of how they are built, they could not meter small volumes accurately. Solenoid valves with precisely timed openings replaced them and reached a **dosing error of about 2 µl**.

**WiFi → USB serial.** The first firmware streamed data over WiFi. In the lab the link lost range and dropped packets, which is unacceptable for experimental data. We decided a cable was the more reliable option: the board now talks to the PC over the ESP32's micro-USB port, and the microSD card keeps a complete local copy regardless of the host.

**Accurate dosing needed a non-blocking design.** In earlier versions the valve dose varied noticeably, because a slow SD write or serial print could delay the moment the valve closed. I rebuilt the firmware around two rules:
1. Each valve is closed by a one-shot **`esp_timer`**, not by the main loop. The close fires on time no matter what the rest of the code is doing.
2. Logging never waits for the SD card. Events go into a **FreeRTOS queue** in RAM, and a separate writer task drains it to the card in the background.

After this change the doses became accurate and repeatable.

## Real-time design (FreeRTOS)

The firmware is built around one rule: **nothing slow can delay a valve or a lick.** Each piece of work runs in the execution context that fits its timing needs.

| Context | Core | Priority | Responsibility |
|---|---|---|---|
| `esp_timer` task (ESP-IDF) | 0 | 22 | Closes a valve when its dose time ends: one GPIO write and one flag, nothing else |
| UART2 driver ISR | – | interrupt | Moves RFID bytes from the hardware FIFO into a 256-byte ring buffer, so no byte is lost while the loop is busy |
| `loopTask` (Arduino) | 1 | 1 | Polls the MPR121, RFID buffer and CLI; opens valves; timestamps and formats events |
| `Task_SDWriter` | 1 | 1 | Drains the event queue to the microSD card and decides when to flush |

```
 lick ─► loopTask ─► GPIO HIGH + esp_timer_start_once(dose) ──► [esp_timer task, prio 22] ─► GPIO LOW
             │
             └─► logEvent() ─► xQueueSend(…, 0) ─► [queue 64 × 128 B] ─► Task_SDWriter ─► SD.println / flush
```

- **Timing-critical work runs at the highest priority and does almost nothing.** The valve close runs in the high-priority `esp_timer` task on the other core. It cannot be held up by the loop, the serial port or the SD card, and the callback contains no logging, no I²C and no allocation.
- **Blocking I/O is isolated (producer/consumer).** An SD write or flush can stall for tens of milliseconds, so it lives in its own task fed by a FreeRTOS queue. The producer sends with a **zero timeout**, so the sensor loop never waits; if the queue ever fills, the event is reported instead of stalling the loop. The writer blocks on `xQueueReceive` and uses no CPU when there is nothing to write. When it does run, the 1 ms scheduler tick time-slices it with the loop at the same priority, so lick polling continues during card writes.
- **Each resource has one owner instead of a mutex.** The I²C bus (MPR121, RTC) and the USB serial port are used only from `loopTask`, and the SD file is written only by `Task_SDWriter` while a session runs. With no shared locks, there is no priority inversion and no deadlock to reason about. Cross-core state is limited to single-word `volatile` flags.
- **The MPR121 IRQ line is a data-ready flag, not an ISR.** An I²C read cannot be done inside an interrupt handler. So the loop checks the IRQ pin, which costs nothing, and talks to the sensor only when a touch state has changed, with a 40 ms fallback poll in case an edge is missed.
- **Timestamps never touch the bus.** The RTC is read once at boot and copied into the ESP32 system clock. After that, every event is stamped from RAM (`gettimeofday`, 1 ms resolution), which keeps the I²C bus free for the lick sensor during fast lick bursts.

More detail in [`docs/firmware.md`](docs/firmware.md).

## Specifications

| | |
|---|---|
| MCU | ESP32 DevKit V1 (ESP32-WROOM-32) |
| Input voltage | 12 V DC (barrel jack) |
| PCB | 2-layer, all through-hole, main board + break-off RFID adapter |
| Outputs | 2× solenoid valve (IRL540N, 12 V) |
| Inputs | 2× capacitive lick electrode, RFID reader, nose-poke (reserved) |
| Storage | microSD, one CSV file per session |
| Host interface | USB serial CLI, 115200 baud |
| Design tool | EasyEDA |

## Gallery

### Experimental setup

| Setup in the lab | |
|---|---|
| ![The SmartBoard in the experimental setup](docs/img/experiment-setup.jpg) | <!-- TODO: experimental setup photo --> |
| <!-- TODO --> | <!-- TODO --> |

<sub>The 3D-printed housings and the overhead camera belong to the lab's existing setup and are not part of this project.</sub>

### PCB

| PCB layout (EasyEDA): main board + break-off RFID adapter |
|---|
| ![PCB layout](docs/img/pcb-layout.png) |

## Firmware

[`firmware/`](firmware/) is the PlatformIO project that ran the experiment. It handles the lick sensor, the valves, the RFID reader, the RTC, SD logging, and a serial command line.

```bash
cd firmware
pio run --target upload
pio device monitor   # 115200 baud
```

Type `/help` in the monitor to see the commands. The basic workflow is to set the RTC once (`/rtc set 2026-08-10 13:00:00`), check the hardware (`/status`), then run `/exp start` … `/exp stop`. Each session is saved as `/exp_YYYYMMDD_HHMMSS.csv`:

```
timestamp,event_type,event_value,elapsed_ms
2026-08-10 13:05:12.418,RFID,<tag id>,4120
2026-08-10 13:05:13.002,LICK_0,1,4704
2026-08-10 13:05:13.003,VALVE_WATER,AUTO_20ms,4705
```

The task layout, the full command list and the log format are described in [`docs/firmware.md`](docs/firmware.md).

## Repository structure

```
hardware/
  schematic.pdf        schematic
  bom.csv              bill of materials
  easyeda/             EasyEDA source files
  gerbers.zip          fabrication files
firmware/              PlatformIO firmware (ESP32)
docs/
  firmware.md          firmware architecture, CLI and log format
  img/                 photos and PCB layout
```

## My role

I received only the list of requirements. Everything after that was my own work: choosing the MCU and modules, the schematic, PCB layout, ordering the board, hand-soldering and bring-up, and writing and iterating on the firmware until the dosing was accurate and the data reliable.

## License

Released under the [MIT License](LICENSE).
