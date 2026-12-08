# Firmware

PlatformIO project for the ESP32 DevKit V1 (Arduino framework), located in [`../firmware/`](../firmware/).

Libraries: `adafruit/RTClib`, `adafruit/Adafruit MPR121`, plus the built-in `Wire`, `SPI`, `SD`, `esp_timer` and FreeRTOS.

## Pin map

| Function | ESP32 GPIO | Notes |
|---|---|---|
| Valve 1 (lick electrode 0) | 25 | `HIGH` opens; drives Q1 → connector PWR1 |
| Valve 2 (lick electrode 1) | 26 | `HIGH` opens; drives Q2 → connector PWR2 |
| MPR121 I²C | 21 (SDA), 22 (SCL) | address `0x5A`, bus at 400 kHz |
| MPR121 IRQ | 4 | active `LOW`, input pull-up |
| PCF8523 RTC | 21, 22 | address `0x68`, shares the I²C bus |
| microSD (SPI) | 18 (SCK), 19 (MISO), 23 (MOSI), 5 (CS) | FAT, `SD.h` |
| RFID ID-20LA | 16 (RX2) | UART2, 9600 baud, 8N1 |
| Nose-poke | 33 | on the PCB, not used by this firmware |

## Architecture

```
            ┌──────────────── loop() ────────────────┐
 MPR121 ──► │ checkLickometer() ─► openValve() ──────┼──► esp_timer one-shot ──► valve closes
 RFID   ──► │ checkRfid()                            │
 USB    ──► │ checkCli()                             │
            └──────────┬─────────────────────────────┘
                       │ logEvent(): timestamp from RAM clock
                       ├──► Serial (USB)
                       └──► FreeRTOS queue (64 entries) ──► Task_SDWriter ──► microSD CSV
```

- **Main loop.** Polls the three inputs and never blocks. The MPR121 is read over I²C only when its IRQ line goes low, with a 40 ms fallback poll.
- **Valves.** `openValve*()` drives the pin high and starts a one-shot `esp_timer` for the dose duration. The timer callback drives the pin low. The close time does not depend on what the loop is doing, so slow serial output or card writes cannot lengthen a dose.
- **Timestamps.** At boot, and after `/rtc set`, the PCF8523 time is copied into the ESP32 system clock (`settimeofday`, UTC). Each event is then stamped from `gettimeofday()` with millisecond resolution, without touching the I²C bus. This keeps the bus free for the lick sensor during fast lick bursts.
- **Logging.** `logEvent()` formats one CSV line, prints it to USB serial, and, while an experiment is running, pushes a copy into a FreeRTOS queue with zero wait time. A separate task, `Task_SDWriter`, drains the queue to the open file and flushes when the queue is empty or at least every 5 s. `/exp stop` drains the remaining entries, then flushes and closes the file.
- **Lick detection.** A lick is a rising edge on electrode 0 or 1, with a 20 ms debounce per channel. Each lick is logged as `LICK_0`/`LICK_1` and opens the matching valve for its default duration.
- **RFID.** The ID-20LA sends ASCII frames `STX … ETX`. The first 10 characters of each frame are logged as the tag.

## Tasks, interrupts and timing

| Context | Created by | Core | Priority | Stack | Blocks on |
|---|---|---|---|---|---|
| `esp_timer` task | ESP-IDF, at startup | 0 | 22 | 4 KB | timer notification |
| UART2 RX ISR | `Serial2.begin()` | – | interrupt | – | – |
| `loopTask` | Arduino core | 1 | 1 | 8 KB | never (pure polling) |
| `Task_SDWriter` | `xTaskCreatePinnedToCore(…, 1, …, 1)` | 1 | 1 | 4 KB | `xQueueReceive`, 100 ms timeout |
| IDLE0 / IDLE1 | FreeRTOS | 0 / 1 | 0 | – | – |

WiFi and Bluetooth are not started, so Core 0 is almost idle and the `esp_timer` task gets it to itself.

**Valve dose timing.** The two valve timers are created with `dispatch_method = ESP_TIMER_TASK`. When a dose ends, the hardware timer interrupt wakes the `esp_timer` task. That task has a higher priority than any application task and runs on the other core, so the valve closes on schedule even if Core 1 is in the middle of an SD flush or a long serial print. The callbacks only drive the pin low and clear an `isOpen` flag. Opening a valve again while it is already open first stops the timer and then restarts it, so the dose is measured from the most recent lick.

**Event pipeline.** `logEvent()` runs in `loopTask`:
1. Reads the system clock (no I²C traffic).
2. Formats one CSV line into a fixed 128-byte `LogMsg` on the stack (no heap allocation).
3. Prints the line to USB serial.
4. If a session is running, calls `xQueueSend(xSdQueue, &msg, 0)`. The queue stores a copy, so the stack buffer can be reused immediately. With a timeout of 0 the call never blocks; on overflow a warning is printed and the loop carries on.

`Task_SDWriter` is the only task that writes to the open file. It flushes as soon as the queue is empty, and at least every 5 s during a long burst. This bounds data loss on a power cut to the last few seconds, without flushing after every line.

**Session stop.** `/exp stop` logs `EXP,STOPPED` and clears the `expRunning` flag, so no new events are queued. It then waits 150 ms for the writer to finish its current line, drains the remaining queue entries itself, flushes and closes the file.

**Resource ownership.**

| Resource | Owner | Why no mutex is needed |
|---|---|---|
| I²C bus (MPR121, PCF8523) | `loopTask` | RTC is read only at boot and on CLI commands, both in the loop |
| USB `Serial` | `loopTask` | timer callbacks and the SD task never print |
| SD file | `Task_SDWriter` during a session | the loop only opens it before a session and closes it after |
| valve GPIO + `isOpen` flags | loop opens, `esp_timer` task closes | single-word `volatile` writes, atomic on the ESP32 |

Defaults are set at the top of `src/main.cpp`:

```cpp
#define DEFAULT_VALVE_WATER_MS  20    // valve 1 dose (ms)
#define DEFAULT_VALVE_OTHER_MS  20    // valve 2 dose (ms)
#define LICK_DEBOUNCE_MS        20
#define SD_QUEUE_SIZE           64
#define SD_FLUSH_INTERVAL_MS    5000
```

## Serial CLI (115200 baud)

On boot the board prints a self-test report: RTC, MPR121, SD card and RFID UART. It then shows the `CAGE>` prompt. When a log line arrives while you are typing a command, the prompt line is erased, the log line is printed, and the prompt is redrawn together with what you had typed so far. A plain `\r` redraw is used because the PlatformIO serial monitor does not support ANSI split-screen sequences.

| Command | Action |
|---|---|
| `/help` | List commands |
| `/status` | Experiment state and duration, system time, RTC/MPR121/SD status, valve states and defaults, SD queue usage, last RFID tag |
| `/exp start` | Create `/exp_YYYYMMDD_HHMMSS.csv`, write the header, start logging to the card |
| `/exp stop` | Drain the queue, flush and close the file |
| `/vlv1 open [ms]` · `/vlv2 open [ms]` | Open a valve manually for the default or the given time |
| `/vlv1 close` · `/vlv2 close` | Close a valve immediately |
| `/vlv1 time set <ms>` · `/vlv2 time set <ms>` | Change the default dose time (5–10000 ms) |
| `/rtc get` | Read the time directly from the PCF8523 |
| `/rtc set YYYY-MM-DD HH:MM:SS` | Set the RTC and resync the system clock |

## Log format

One CSV file per session:

| Column | Meaning |
|---|---|
| `timestamp` | `YYYY-MM-DD HH:MM:SS.mmm` from the RTC-synced system clock |
| `event_type` | `SYSTEM`, `EXP`, `LICK_0`, `LICK_1`, `VALVE_WATER`, `VALVE_OTHER`, `RFID` |
| `event_value` | e.g. `STARTED`, `1`, `AUTO_20ms`, `MANUAL_150ms`, `MANUAL_CLOSE`, tag ID |
| `elapsed_ms` | milliseconds since `/exp start` |

Example:

```
timestamp,event_type,event_value,elapsed_ms
2026-08-10 13:05:08.298,EXP,STARTED,0
2026-08-10 13:05:12.418,RFID,<tag id>,4120
2026-08-10 13:05:13.002,LICK_0,1,4704
2026-08-10 13:05:13.003,VALVE_WATER,AUTO_20ms,4705
```
