# SmartBoard: ESP32 controller for a behavioral home-cage

SmartBoard is a custom **ESP32-based controller** for a two-bottle preference experiment in mice. It identifies animals by RFID, detects licks on two drinking spouts, delivers timed fluid doses through solenoid valves, and records every event with a real-time timestamp to a microSD card.

The hardware and firmware were developed during an internship at the **Nencki Institute of Experimental Biology**, Polish Academy of Sciences (PAN), Warsaw.

| Assembled board | Board with peripherals connected |
|---|---|
| ![Close-up of the assembled SmartBoard](docs/img/board-closeup.jpg) | ![SmartBoard with valves, RFID reader and sensors connected](docs/img/board-peripherals.jpg) |

---

## Requirements

- **Animal identification:** assign every event to a specific animal
- **Lick detection:** register licks on two separate spouts
- **Fluid delivery:** dispense a small, repeatable dose of one of two fluids after each lick
- **Timekeeping:** timestamp every event in wall-clock time, retained through power loss
- **Data logging:** store all events in a file format suitable for offline analysis
- **Nose-poke input:** IR beam-break sensor (provided in hardware; not used in the final experiment protocol)

## Hardware overview

| Function | Component | Interface | ESP32 pins | Connector |
|---|---|---|---|---|
| Animal identification | ID-20LA 125 kHz RFID reader | UART2, 9600 baud | 16 (RX) | 3-pin, separate adapter board |
| Lick detection | MPR121 capacitive touch breakout | I²C + IRQ | 21 (SDA), 22 (SCL), 4 (IRQ) | 5.0 mm screw terminal, 2 electrodes |
| Fluid delivery | 2× 12 V solenoid valve | IRL540N low-side switch, flyback diode | 25 (valve 1), 26 (valve 2) | 2-pin JST-style |
| Timekeeping | Adafruit PCF8523 RTC breakout, coin-cell backup | I²C | 21, 22 (shared bus) | header |
| Data logging | microSD card module | SPI | 18 (SCK), 19 (MISO), 23 (MOSI), 5 (CS) | header |
| Nose-poke (reserved) | IR beam-break input, 10 kΩ pull-up | digital input | 33 | 3-pin + 2-pin supply |
| Host interface | ESP32 DevKit USB | USB serial, 115200 baud | – | micro-USB |
| Power | 12 V adapter → LM2596 buck → 5 V → on-board LDO → 3.3 V | – | – | DC barrel jack |

Schematic: [`hardware/schematic.pdf`](hardware/schematic.pdf) · BOM: [`hardware/bom.csv`](hardware/bom.csv)

## Design decisions

- **Microcontroller.** The ESP32 was selected over an Arduino Mega for its lower cost, higher processing power, dual-core FreeRTOS environment and compact DevKit footprint, which suits a custom carrier PCB.
- **Modular construction.** The MCU, MPR121, RTC, microSD reader and buck converter are commercial breakout modules mounted in female headers. Each module can be tested and replaced independently, which simplifies maintenance during long-running experiments.
- **Power distribution.** A single 12 V input supplies the solenoid valves directly. An LM2596 buck converter generates the 5 V rail for the ESP32 and the SD module; the ESP32's on-board regulator provides 3.3 V for the sensors.
- **Valve drivers.** Each solenoid is switched by an IRL540N logic-level MOSFET, fully enhanced at the ESP32's 3.3 V output. Each gate has a 220 Ω series resistor and a 10 kΩ pull-down to keep the valves closed during boot and reset, and each coil has a flyback diode.
- **Panelized RFID adapter.** The adapter board for the ID-20LA reader is panelized with the main board and separated after fabrication. This allows the reader to be mounted at the cage, connected by a 3-wire cable, without a separate PCB order.
- **Through-hole assembly.** All components are THT, allowing hand assembly and on-site repair.

## Design iterations

**Fluid delivery: peristaltic pumps → solenoid valves.** Peristaltic pumps were evaluated first. Without dedicated drivers, and given their mechanical design, they could not meter small volumes with sufficient accuracy. Solenoid valves with precisely timed openings replaced them, achieving a **dosing error of approximately 2 µl**.

**Communication: WiFi → USB serial.** The initial firmware transmitted data over WiFi, which suffered from range loss and packet drops in the laboratory. Communication was moved to a wired USB serial link, and the microSD card keeps a complete local record independent of the host PC.

**Dosing accuracy: non-blocking firmware.** In earlier versions, SD writes and serial output could delay valve closure, producing inconsistent doses. The firmware was restructured so that valve timing is handled by a dedicated timer and SD writes run asynchronously in a separate task. With this change, doses became consistent and repeatable.

## Firmware architecture

The firmware separates time-critical operations from slow I/O:

- **Valve timing.** Each valve is opened in the main loop and closed by a one-shot `esp_timer`. The timer callback runs in a high-priority system task on the second core, so dose duration is unaffected by other activity.
- **SD logging.** Events are placed in a FreeRTOS queue. A dedicated task, `Task_SDWriter`, writes them to the card, so the main loop never waits for SD operations.
- **RFID reception.** Incoming bytes are buffered by the UART interrupt handler and processed by the main loop, so no data is lost while the loop is busy.
- **Lick detection.** The main loop monitors the MPR121 IRQ line and reads the sensor over I²C only when the touch state changes.
- **Timestamps.** The RTC is read at startup and used to set the ESP32 system clock. Events are then timestamped from the system clock, with no I²C access per event.
- **Shared resources.** Each peripheral is accessed from a single task, so no mutexes are required.

Details, including the full task table, are in [`docs/firmware.md`](docs/firmware.md).

## Specifications

| | |
|---|---|
| MCU | ESP32 DevKit V1 (ESP32-WROOM-32) |
| Input voltage | 12 V DC |
| PCB | 2-layer, through-hole, main board with panelized RFID adapter |
| Outputs | 2× solenoid valve (12 V) |
| Inputs | 2× capacitive lick electrode, RFID reader, nose-poke (reserved) |
| Storage | microSD, one CSV file per session |
| Host interface | USB serial CLI, 115200 baud |
| Design tool | EasyEDA |

## Gallery

### Experimental setup

| Setup in the laboratory | |
|---|---|
| ![SmartBoard in the experimental setup](docs/img/experiment-setup.jpg) | <!-- TODO: experimental setup photo --> |
| <!-- TODO --> | <!-- TODO --> |

<sub>The 3D-printed housings and the overhead camera are part of the laboratory's existing setup and are not included in this project.</sub>

### PCB

| PCB layout (EasyEDA): main board and RFID adapter |
|---|
| ![PCB layout](docs/img/pcb-layout.png) |

## Usage

[`firmware/`](firmware/) contains the PlatformIO project used in the experiment.

```bash
cd firmware
pio run --target upload
pio device monitor   # 115200 baud
```

The device is controlled through a serial command-line interface (`/help` lists all commands). A typical session:

1. Set the RTC once: `/rtc set YYYY-MM-DD HH:MM:SS`
2. Verify the hardware: `/status`
3. Start and stop recording: `/exp start`, `/exp stop`

Each session is saved as `/exp_YYYYMMDD_HHMMSS.csv`:

```
timestamp,event_type,event_value,elapsed_ms
2026-08-10 13:05:12.418,RFID,<tag id>,4120
2026-08-10 13:05:13.002,LICK_0,1,4704
2026-08-10 13:05:13.003,VALVE_WATER,AUTO_20ms,4705
```

The full command reference and log format are documented in [`docs/firmware.md`](docs/firmware.md).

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

Starting from a list of requirements, I was responsible for component selection, schematic design, PCB layout, assembly and bring-up, and the complete firmware.

## License

Released under the [MIT License](LICENSE).
