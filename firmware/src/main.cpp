#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include "RTClib.h"
#include <Adafruit_MPR121.h>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <sys/time.h>

// ============================================================================
// 1. HARDWARE PIN DEFINITIONS
// ============================================================================
const int SD_CS             = 5;
const int SD_MOSI           = 23;
const int SD_MISO           = 19;
const int SD_SCK            = 18;

const int PIN_IRQ_MPR       = 4;    // MPR121 IRQ interrupt pin (Active LOW)
const int PIN_VALVE_WATER   = 25;   // Valve 1 (Water / Reward)
const int PIN_VALVE_OTHER   = 26;   // Valve 2 (Secondary solution)
const int PIN_RFID_RX       = 16;   // UART2 RX
const int PIN_RFID_TX       = 17;   // UART2 TX

const int PIN_I2C_SDA       = 21;
const int PIN_I2C_SCL       = 22;

// ============================================================================
// 2. CONFIGURATION DEFAULTS
// ============================================================================
#define DEFAULT_VALVE_WATER_MS  20   // Default duration for Valve 1 (ms)
#define DEFAULT_VALVE_OTHER_MS  20   // Default duration for Valve 2 (ms)
#define LICK_DEBOUNCE_MS        20    // Debounce duration for electrodes (ms)
#define SD_QUEUE_SIZE           64    // Async RAM queue capacity
#define SD_FLUSH_INTERVAL_MS    5000  // SD buffer flush interval (ms)

// ============================================================================
// 3. STRUCTURES & GLOBAL VARIABLES
// ============================================================================
struct LogMsg {
    char text[128];
};

RTC_PCF8523 rtc;
Adafruit_MPR121 cap = Adafruit_MPR121();
File currentLogFile;
QueueHandle_t xSdQueue = NULL;
volatile bool sdFileOpen = false;

// Hardware valve timers (1 ms precision)
esp_timer_handle_t waterValveTimer = NULL;
esp_timer_handle_t otherValveTimer = NULL;
volatile bool isWaterValveOpen = false;
volatile bool isOtherValveOpen = false;
volatile uint32_t valveWaterDurationMs = DEFAULT_VALVE_WATER_MS;
volatile uint32_t valveOtherDurationMs = DEFAULT_VALVE_OTHER_MS;

// Hardware status
bool rtcFound = false;
bool mprFound = false;
bool sdFound  = false;

// RFID state
String lastRfidTag = "--";
String rfidBuffer = "";

// Experiment state
bool expRunning = false;
unsigned long expStartTimeMs = 0;
String currentFilename = "";

// Interactive CLI state & prompt control
String currentCliInput = "";
volatile bool isPromptVisible = false;

// Forward declarations
void logEvent(const char* eventType, const char* eventValue);
void renderPrompt();

// ============================================================================
// 4. HARDWARE VALVE TIMEOUT CALLBACKS (IRAM - 1 MS PRECISION)
// ============================================================================
void IRAM_ATTR onWaterValveTimeout(void* arg) {
    digitalWrite(PIN_VALVE_WATER, LOW);
    isWaterValveOpen = false;
}

void IRAM_ATTR onOtherValveTimeout(void* arg) {
    digitalWrite(PIN_VALVE_OTHER, LOW);
    isOtherValveOpen = false;
}

void openValveWater(uint32_t durationMs, const char* mode = "AUTO") {
    esp_timer_stop(waterValveTimer);
    digitalWrite(PIN_VALVE_WATER, HIGH);
    isWaterValveOpen = true;
    esp_timer_start_once(waterValveTimer, (uint64_t)durationMs * 1000ULL);

    char valStr[32];
    snprintf(valStr, sizeof(valStr), "%s_%ums", mode, durationMs);
    logEvent("VALVE_WATER", valStr);
}

void openValveOther(uint32_t durationMs, const char* mode = "AUTO") {
    esp_timer_stop(otherValveTimer);
    digitalWrite(PIN_VALVE_OTHER, HIGH);
    isOtherValveOpen = true;
    esp_timer_start_once(otherValveTimer, (uint64_t)durationMs * 1000ULL);

    char valStr[32];
    snprintf(valStr, sizeof(valStr), "%s_%ums", mode, durationMs);
    logEvent("VALVE_OTHER", valStr);
}

void closeValveWater() {
    esp_timer_stop(waterValveTimer);
    digitalWrite(PIN_VALVE_WATER, LOW);
    isWaterValveOpen = false;
    logEvent("VALVE_WATER", "MANUAL_CLOSE");
}

void closeValveOther() {
    esp_timer_stop(otherValveTimer);
    digitalWrite(PIN_VALVE_OTHER, LOW);
    isOtherValveOpen = false;
    logEvent("VALVE_OTHER", "MANUAL_CLOSE");
}

// ============================================================================
// 5. RTC (PCF8523) TIME SYSTEM & TIMESTAMPS
// ============================================================================
// Sync PCF8523 hardware time into ESP32 system POSIX clock
bool syncInternalTimeWithRtc() {
    if (!rtcFound) return false;
    DateTime now = rtc.now();
    if (!now.isValid() || now.year() < 2024 || now.year() > 2099) {
        return false;
    }
    struct tm t;
    t.tm_year = now.year() - 1900;
    t.tm_mon  = now.month() - 1;
    t.tm_mday = now.day();
    t.tm_hour = now.hour();
    t.tm_min  = now.minute();
    t.tm_sec  = now.second();
    t.tm_isdst = -1;
    time_t epoch = mktime(&t);
    struct timeval tv = { .tv_sec = epoch, .tv_usec = 0 };
    settimeofday(&tv, NULL);
    Serial.printf("[SYNC] Read from RTC: %04d-%02d-%02d %02d:%02d:%02d\n",
                  now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second());
    return true;
}

// Continuously advancing millisecond-precision timestamp (YYYY-MM-DD HH:MM:SS.mmm)
void getTimestamp(char* outBuf, size_t bufSize) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm* tmInfo = localtime(&tv.tv_sec);
    int millisPart = tv.tv_usec / 1000;
    snprintf(outBuf, bufSize, "%04d-%02d-%02d %02d:%02d:%02d.%03d",
             tmInfo->tm_year + 1900, tmInfo->tm_mon + 1, tmInfo->tm_mday,
             tmInfo->tm_hour, tmInfo->tm_min, tmInfo->tm_sec, millisPart);
}

// ============================================================================
// 6. CLEAN LOGGING & ASYNC QUEUE DISPATCH
// ============================================================================
void renderPrompt() {
    if (isPromptVisible) return;
    Serial.print(F("CAGE> "));
    if (currentCliInput.length() > 0) {
        Serial.print(currentCliInput);
    }
    isPromptVisible = true;
}

void printLogClean(const char* logLine) {
    if (isPromptVisible) {
        // Erase active prompt line completely
        int clearLen = 6 + (int)currentCliInput.length();
        Serial.print('\r');
        for (int i = 0; i < clearLen; i++) {
            Serial.print(' ');
        }
        Serial.print('\r');
        isPromptVisible = false;
    }

    Serial.println(logLine);

    renderPrompt();
}

void logEvent(const char* eventType, const char* eventValue) {
    char ts[25];
    getTimestamp(ts, sizeof(ts));
    // Elapsed time: duration since experiment start if running, or 0 if not running
    uint32_t elapsed = expRunning ? (millis() - expStartTimeMs) : 0;

    LogMsg msg;
    snprintf(msg.text, sizeof(msg.text), "%s,%s,%s,%u", ts, eventType, eventValue, elapsed);

    // Print cleanly to Serial without colliding with prompt
    printLogClean(msg.text);

    // Push into RAM queue for async SD writer (< 1 µs, never blocks sensor loop)
    if (expRunning && sdFound && sdFileOpen && xSdQueue != NULL) {
        if (xQueueSend(xSdQueue, &msg, 0) != pdTRUE) {
            printLogClean("[SD_WARN] Storage queue full! Event dropped.");
        }
    }
}

// ============================================================================
// 7. BACKGROUND ASYNC SD STORAGE TASK (CORE 1)
// ============================================================================
void Task_SDWriter(void* pvParameters) {
    LogMsg msg;
    unsigned long lastFlush = millis();

    for (;;) {
        if (xQueueReceive(xSdQueue, &msg, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (sdFileOpen && currentLogFile) {
                currentLogFile.println(msg.text);

                if (uxQueueMessagesWaiting(xSdQueue) == 0 || (millis() - lastFlush >= SD_FLUSH_INTERVAL_MS)) {
                    currentLogFile.flush();
                    lastFlush = millis();
                }
            }
        } else {
            if (sdFileOpen && currentLogFile && (millis() - lastFlush >= SD_FLUSH_INTERVAL_MS)) {
                currentLogFile.flush();
                lastFlush = millis();
            }
        }
    }
}

// ============================================================================
// 8. EXPERIMENT STATE MANAGEMENT
// ============================================================================
String generateNextFilename() {
    char tsBuf[25];
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm* tmInfo = localtime(&tv.tv_sec);
    char buf[32];
    snprintf(buf, sizeof(buf), "/exp_%04d%02d%02d_%02d%02d%02d.csv",
             tmInfo->tm_year + 1900, tmInfo->tm_mon + 1, tmInfo->tm_mday,
             tmInfo->tm_hour, tmInfo->tm_min, tmInfo->tm_sec);
    return String(buf);
}

void startExperiment() {
    if (expRunning) {
        printLogClean("[EXP_ERR] Experiment is already running!");
        return;
    }

    if (!sdFound) {
        printLogClean("[EXP_WARN] MicroSD unavailable! Logging only to Serial.");
    } else {
        currentFilename = generateNextFilename();
        currentLogFile = SD.open(currentFilename.c_str(), FILE_WRITE);
        if (currentLogFile) {
            currentLogFile.println("timestamp,event_type,event_value,elapsed_ms");
            currentLogFile.flush();
            sdFileOpen = true;
        } else {
            printLogClean("[SD_ERR] Failed to open file on MicroSD!");
            currentFilename = "";
            sdFileOpen = false;
        }
    }

    expStartTimeMs = millis();
    expRunning = true;
    logEvent("EXP", "STARTED");
    if (sdFileOpen) {
        char info[64];
        snprintf(info, sizeof(info), "[SD] File created: %s", currentFilename.c_str());
        printLogClean(info);
    }
}

void stopExperiment() {
    if (!expRunning) {
        printLogClean("[EXP] Experiment is not running.");
        return;
    }

    logEvent("EXP", "STOPPED");
    expRunning = false;

    vTaskDelay(pdMS_TO_TICKS(150));

    if (sdFileOpen && currentLogFile) {
        LogMsg msg;
        while (xQueueReceive(xSdQueue, &msg, 0) == pdTRUE) {
            currentLogFile.println(msg.text);
        }
        currentLogFile.flush();
        currentLogFile.close();
        sdFileOpen = false;
        char info[64];
        snprintf(info, sizeof(info), "[SD] File closed safely: %s", currentFilename.c_str());
        printLogClean(info);
    }
    currentFilename = "";
}

// ============================================================================
// 9. MPR121 LICKOMETER SENSING (HARDWARE IRQ + NON-BLOCKING)
// ============================================================================
void checkLickometer() {
    if (!mprFound) return;

    // PIN_IRQ_MPR is LOW only when electrode touch state changes
    static unsigned long lastPoll = 0;
    if (digitalRead(PIN_IRQ_MPR) == HIGH && (millis() - lastPoll < 40)) return;
    lastPoll = millis();

    static uint16_t lastTouched = 0;
    static unsigned long lastLickTime[2] = {0, 0};

    uint16_t currTouched = cap.touched();
    unsigned long now = millis();

    // Electrode 0 -> Valve 1 (Water)
    if ((currTouched & (1 << 0)) && !(lastTouched & (1 << 0))) {
        if (now - lastLickTime[0] >= LICK_DEBOUNCE_MS) {
            lastLickTime[0] = now;
            logEvent("LICK_0", "1");
            openValveWater(valveWaterDurationMs, "AUTO");
        }
    }

    // Electrode 1 -> Valve 2 (Secondary)
    if ((currTouched & (1 << 1)) && !(lastTouched & (1 << 1))) {
        if (now - lastLickTime[1] >= LICK_DEBOUNCE_MS) {
            lastLickTime[1] = now;
            logEvent("LICK_1", "1");
            openValveOther(valveOtherDurationMs, "AUTO");
        }
    }

    lastTouched = currTouched;
}

// ============================================================================
// 10. RFID READER (ID-20LA, ASCII frame: STX <data> ETX)
// ============================================================================
void checkRfid() {
    while (Serial2.available() > 0) {
        char c = (char)Serial2.read();

        if (c == 0x02) {
            rfidBuffer = "";
        } else if (c == 0x03) {
            if (rfidBuffer.length() >= 10) {
                String tag = rfidBuffer.substring(0, 10);
                lastRfidTag = tag;
                logEvent("RFID", tag.c_str());
            }
            rfidBuffer = "";
        } else {
            if (rfidBuffer.length() < 20) {
                rfidBuffer += c;
            }
        }
    }
}

// ============================================================================
// 11. SERIAL COMMAND LINE INTERFACE (CLI)
// ============================================================================
void printHelp() {
    Serial.println(F("\n================ AVAILABLE CLI COMMANDS ================"));
    Serial.println(F("  /help                        - Show command reference"));
    Serial.println(F("  /status                      - Hardware & experiment status"));
    Serial.println(F("  /exp start                   - Start experiment & create CSV file"));
    Serial.println(F("  /exp stop                    - Gracefully stop & close file"));
    Serial.println(F("  /vlv1 open [ms]              - Open Valve 1 (e.g. /vlv1 open 150)"));
    Serial.println(F("  /vlv2 open [ms]              - Open Valve 2 (e.g. /vlv2 open 150)"));
    Serial.println(F("  /vlv1 close                  - Immediately close Valve 1"));
    Serial.println(F("  /vlv2 close                  - Immediately close Valve 2"));
    Serial.println(F("  /vlv1 time set <ms>          - Set default time for Valve 1"));
    Serial.println(F("  /vlv2 time set <ms>          - Set default time for Valve 2"));
    Serial.println(F("  /rtc get                     - Read hardware time from PCF8523"));
    Serial.println(F("  /rtc set YYYY-MM-DD HH:MM:SS - Set RTC hardware date and time"));
    Serial.println(F("========================================================\n"));
}

void printStatus() {
    Serial.println(F("\n------------------ SYSTEM STATUS ------------------"));
    Serial.printf("  Experiment    : %s\n", expRunning ? "RECORDING" : "STOPPED");
    if (expRunning) {
        uint32_t runTime = (millis() - expStartTimeMs) / 1000;
        Serial.printf("  Duration      : %02u:%02u:%02u | File: %s\n",
                      runTime / 3600, (runTime % 3600) / 60, runTime % 60, currentFilename.c_str());
    }
    char ts[25];
    getTimestamp(ts, sizeof(ts));
    Serial.printf("  System Time   : %s\n", ts);
    Serial.printf("  RTC PCF8523   : %s\n", rtcFound ? "ONLINE (0x68)" : "NOT DETECTED");
    Serial.printf("  MPR121        : %s\n", mprFound ? "ONLINE (0x5A)" : "NOT DETECTED");
    Serial.printf("  MicroSD       : %s\n", sdFound ? "MOUNTED (SPI)" : "NOT DETECTED");
    Serial.printf("  Valve 1 (Water, 25) : %s (Default: %u ms)\n", isWaterValveOpen ? "OPEN" : "CLOSED", valveWaterDurationMs);
    Serial.printf("  Valve 2 (Other, 26) : %s (Default: %u ms)\n", isOtherValveOpen ? "OPEN" : "CLOSED", valveOtherDurationMs);
    if (xSdQueue != NULL) {
        Serial.printf("  SD RAM Buffer : %u / %u pending entries\n",
                      uxQueueMessagesWaiting(xSdQueue), SD_QUEUE_SIZE);
    }
    Serial.printf("  Last RFID Tag : %s\n", lastRfidTag.c_str());
    Serial.println(F("---------------------------------------------------\n"));
}

void processCliCommand(const String& cmd) {
    if (cmd == "/help") {
        printHelp();
    } else if (cmd == "/status") {
        printStatus();
    } else if (cmd == "/exp start") {
        startExperiment();
    } else if (cmd == "/exp stop") {
        stopExperiment();
    } else if (cmd.startsWith("/vlv1 open")) {
        String arg = cmd.substring(10);
        arg.trim();
        uint32_t d = (arg.length() > 0) ? arg.toInt() : valveWaterDurationMs;
        openValveWater(d, "MANUAL");
    } else if (cmd.startsWith("/vlv2 open")) {
        String arg = cmd.substring(10);
        arg.trim();
        uint32_t d = (arg.length() > 0) ? arg.toInt() : valveOtherDurationMs;
        openValveOther(d, "MANUAL");
    } else if (cmd == "/vlv1 close") {
        closeValveWater();
    } else if (cmd == "/vlv2 close") {
        closeValveOther();
    } else if (cmd.startsWith("/vlv1 time set")) {
        uint32_t val = cmd.substring(14).toInt();
        if (val >= 5 && val <= 10000) {
            valveWaterDurationMs = val;
            Serial.printf("[VALVE1] Default duration set to: %u ms\n", valveWaterDurationMs);
        } else {
            Serial.println(F("[VALVE1_ERR] Invalid time (5-10000 ms)"));
        }
    } else if (cmd.startsWith("/vlv2 time set")) {
        uint32_t val = cmd.substring(14).toInt();
        if (val >= 5 && val <= 10000) {
            valveOtherDurationMs = val;
            Serial.printf("[VALVE2] Default duration set to: %u ms\n", valveOtherDurationMs);
        } else {
            Serial.println(F("[VALVE2_ERR] Invalid time (5-10000 ms)"));
        }
    } else if (cmd == "/rtc get") {
        if (rtcFound) {
            DateTime now = rtc.now();
            Serial.printf("[RTC] PCF8523 Time: %04d-%02d-%02d %02d:%02d:%02d\n",
                          now.year(), now.month(), now.day(),
                          now.hour(), now.minute(), now.second());
        } else {
            Serial.println(F("[RTC_ERR] RTC is not initialized."));
        }
    } else if (cmd.startsWith("/rtc set")) {
        String dtStr = cmd.substring(8);
        dtStr.trim();
        int y, m, d, h, mi, s;
        if (sscanf(dtStr.c_str(), "%d-%d-%d %d:%d:%d", &y, &m, &d, &h, &mi, &s) == 6) {
            if (y >= 2024 && y <= 2099 && m >= 1 && m <= 12 && d >= 1 && d <= 31 &&
                h >= 0 && h <= 23 && mi >= 0 && mi <= 59 && s >= 0 && s <= 59) {
                
                rtc.adjust(DateTime(y, m, d, h, mi, s));
                rtc.start();
                rtcFound = true;
                syncInternalTimeWithRtc();
                Serial.printf("[RTC] Hardware clock successfully set to: %04d-%02d-%02d %02d:%02d:%02d\n",
                              y, m, d, h, mi, s);
            } else {
                Serial.println(F("[RTC_ERR] Time values out of range!"));
            }
        } else {
            Serial.println(F("[RTC_ERR] Format invalid! Use: /rtc set YYYY-MM-DD HH:MM:SS"));
        }
    } else {
        Serial.printf("[CLI_ERR] Unknown command: '%s'. Type /help for list.\n", cmd.c_str());
    }
}

void checkCli() {
    while (Serial.available() > 0) {
        char c = (char)Serial.read();

        if (c == '\n' || c == '\r') {
            if (c == '\r' && Serial.peek() == '\n') {
                Serial.read(); // Consume paired \n in CRLF
            }
            Serial.println(); // Move to new line
            isPromptVisible = false;
            String cmd = currentCliInput;
            currentCliInput = "";
            cmd.trim();
            if (cmd.length() > 0) {
                processCliCommand(cmd);
            }
            renderPrompt();
        } else if (c == 0x08 || c == 0x7F) { // Backspace
            if (currentCliInput.length() > 0) {
                currentCliInput.remove(currentCliInput.length() - 1);
                Serial.print(F("\b \b"));
            }
        } else if (c >= 32 && c <= 126) { // Printable characters echo
            if (currentCliInput.length() < 64) {
                currentCliInput += c;
                Serial.write(c);
            }
        }
    }
}

// ============================================================================
// 12. SYSTEM BOOTSTRAP & INITIALIZATION
// ============================================================================
void setup() {
    Serial.begin(115200);
    delay(200);

    // Set POSIX timezone to UTC/GMT0 so mktime and localtime never apply unwanted offsets
    setenv("TZ", "GMT0", 1);
    tzset();

    Serial.println(F("\n========================================================"));
    Serial.println(F("   SMARTBOARD BEHAVIORAL CAGE CONTROLLER (ESP32)"));
    Serial.println(F("   Firmware: Simplified Real-Time Core v2.1"));
    Serial.println(F("========================================================"));

    // 1. Valves
    pinMode(PIN_VALVE_WATER, OUTPUT);
    pinMode(PIN_VALVE_OTHER, OUTPUT);
    digitalWrite(PIN_VALVE_WATER, LOW);
    digitalWrite(PIN_VALVE_OTHER, LOW);

    // 2. Hardware timers for valves (1 ms precision)
    esp_timer_create_args_t waterArgs = {
        .callback = &onWaterValveTimeout,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "vlv_water"
    };
    esp_timer_create(&waterArgs, &waterValveTimer);

    esp_timer_create_args_t otherArgs = {
        .callback = &onOtherValveTimeout,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "vlv_other"
    };
    esp_timer_create(&otherArgs, &otherValveTimer);
    Serial.println(F("[VALVES] Hardware timers initialized (1 ms precision)."));

    // 3. I2C Bus Init
    Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
    Wire.setClock(400000);
    Serial.println(F("[I2C]   Bus initialized (SDA:21, SCL:22)."));

    // 4. PCF8523 RTC Init & Oscillator Start
    Serial.print(F("[RTC]   Checking PCF8523 on 0x68... "));
    if (rtc.begin()) {
        rtcFound = true;
        rtc.start(); // Ensure oscillator is running
        if (!rtc.initialized() || rtc.lostPower()) {
            Serial.print(F("(setting compile time) "));
            rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
        }
        DateTime now = rtc.now();
        if (now.year() < 2024 || now.year() > 2099) {
            rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
        }
        syncInternalTimeWithRtc();
        char ts[25];
        getTimestamp(ts, sizeof(ts));
        Serial.printf("OK -> %s\n", ts);
    } else {
        Serial.println(F("NOT DETECTED!"));
    }

    // 5. MPR121 Lickometer Init
    pinMode(PIN_IRQ_MPR, INPUT_PULLUP);
    Serial.print(F("[MPR]   Checking MPR121 on 0x5A... "));
    if (cap.begin(0x5A)) {
        cap.setAutoconfig(true);
        mprFound = true;
        Serial.println(F("OK"));
    } else {
        Serial.println(F("NOT DETECTED!"));
    }

    // 6. MicroSD SPI Init
    Serial.print(F("[SD]    Mounting MicroSD card... "));
    SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
    if (SD.begin(SD_CS)) {
        sdFound = true;
        Serial.println(F("OK"));
    } else {
        Serial.println(F("CARD ABSENT OR SPI MOUNT FAILED!"));
    }

    // 7. FreeRTOS RAM Queue & Background Writer Task (Core 1)
    xSdQueue = xQueueCreate(SD_QUEUE_SIZE, sizeof(LogMsg));
    xTaskCreatePinnedToCore(Task_SDWriter, "Task_SDWriter", 4096, NULL, 1, NULL, 1);
    Serial.println(F("[SD]    Async writer task started on Core 1."));

    // 8. UART2 for RFID (ID-20LA)
    Serial.print(F("[RFID]  Initializing UART2 (RX:16, TX:17)... "));
    Serial2.begin(9600, SERIAL_8N1, PIN_RFID_RX, PIN_RFID_TX);
    Serial.println(F("OK (9600 baud)"));

    Serial.println(F("--------------------------------------------------------"));
    Serial.println(F("[SYSTEM] Ready. Type '/help' for command reference."));
    Serial.println(F("========================================================\n"));

    logEvent("SYSTEM", "BOOT_OK");
}

// ============================================================================
// 13. MAIN LOOP (NON-BLOCKING FAST POLLING)
// ============================================================================
void loop() {
    checkLickometer();    // Fast MPR121 lick sensing (zero lag)
    checkRfid();          // RFID frame receiving
    checkCli();           // CLI console with echo & prompt redraw
}
