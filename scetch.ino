
#define BLYNK_TEMPLATE_ID "TMPL3oznGZifg"
#define BLYNK_TEMPLATE_NAME "New Template"
#define BLYNK_AUTH_TOKEN "3arCMSjQKlY1Zzx26LGONq9-eulJIIhv"

#include <WiFi.h>
#include <BlynkSimpleEsp32.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <math.h>
#include <string.h>

// =====================================================
// HARDWARE
// =====================================================
#define NUM_CELLS 4

const int cellPins[NUM_CELLS] = {34, 35, 32, 33};
const int redLED = 12;
const int yellowLED = 26;
const int greenLED = 27;

LiquidCrystal_I2C lcd(0x27, 16, 2);

char ssid[] = "Wokwi-GUEST";
char pass[] = "";

// =====================================================
// TASK 1: BATTERY ENGINE
// =====================================================
float cellV[NUM_CELLS] = {0};
float previousV[NUM_CELLS] = {-1, -1, -1, -1};

float lowest = 0, highest = 0;
float average = 0, imbalance = 0;
float previousImbalance = -1;

float thresholdV = 0.15;
const float MIN_THRESHOLD = 0.15;
const float MAX_THRESHOLD = 0.30;

const float LOW_VOLTAGE = 1.00;
const float SEVERE_LOW = 0.50;
const float MAX_VOLTAGE = 3.31;
const float CRITICAL_IMBALANCE = 0.40;
const float JUMP_LIMIT = 1.50;

// Demonstration inputs, not real current or SoC measurements.
float dischargeRate = 1.0;
float socPercent = 50.0;

char trend[12] = "Stable";

// =====================================================
// TASK 2 AND 4: SAFETY STATE MACHINE
// =====================================================
enum BMSState {
  NORMAL,
  DEGRADED,
  FAILSAFE,
  SHUTDOWN
};

enum FaultID {
  NO_FAULT,
  LOW_CELL,
  SEVERE_UNDERVOLTAGE,
  OVERVOLTAGE,
  CELL_IMBALANCE,
  SUDDEN_JUMP,
  FROZEN_SENSOR,
  WIFI_LOSS
};

BMSState state = NORMAL;

FaultID activeFault = NO_FAULT;
FaultID latchedFault = NO_FAULT;

bool relayOpen = false;       // Software simulation only
bool faultScreen = false;     // Cleared explicitly with C
bool criticalNow = false;

unsigned long faultTimer = 0;
unsigned long safeTimer = 0;

const unsigned long DEBOUNCE_MS = 500;
const unsigned long RECOVERY_MS = 3000;

// Serial fault injection
int frozenCell = -1;
int invalidCell = -1;

// =====================================================
// TASK 3: LCD
// =====================================================
int page = 0;
unsigned long pageTimer = 0;
unsigned long lcdTimer = 0;

const unsigned long PAGE_MS = 4000;
const unsigned long LCD_REFRESH_MS = 200;

char oldLine0[17] = "";
char oldLine1[17] = "";

// =====================================================
// TASK 5: FIXED-SIZE EVENT QUEUE
// =====================================================
struct Event {
  unsigned long timestamp;
  int fault;
  char code[20];
  char message[64];
};

const int QUEUE_SIZE = 8;
Event queue[QUEUE_SIZE];

int queueHead = 0;
int queueTail = 0;
int queueCount = 0;
unsigned long droppedEvents = 0;

// =====================================================
// TIMERS AND STATISTICS
// =====================================================
unsigned long bootTime;
unsigned long sampleTimer = 0;
unsigned long statusTimer = 0;
unsigned long wifiTimer = 0;
unsigned long blynkTimer = 0;
unsigned long telemetryTimer = 0;
unsigned long ledTimer = 0;

unsigned long faultCount = 0;
unsigned long stateSince = 0;

bool ledOn = false;
bool telemetryDirty = true;
bool wifiWasConnected = false;

// Non-blocking serial input
char serialBuffer[16];
int serialLength = 0;

// =====================================================
// HELPER FUNCTIONS
// =====================================================
const char* stateName(BMSState s) {
  switch (s) {
    case NORMAL: return "NORMAL";
    case DEGRADED: return "DEGRADED";
    case FAILSAFE: return "FAILSAFE";
    case SHUTDOWN: return "SHUTDOWN";
  }
  return "UNKNOWN";
}

const char* faultName(FaultID f) {
  switch (f) {
    case LOW_CELL: return "LOW_CELL";
    case SEVERE_UNDERVOLTAGE: return "SEVERE_UV";
    case OVERVOLTAGE: return "OVERVOLTAGE";
    case CELL_IMBALANCE: return "IMBALANCE";
    case SUDDEN_JUMP: return "SUDDEN_JUMP";
    case FROZEN_SENSOR: return "FROZEN_SENSOR";
    case WIFI_LOSS: return "WIFI_LOSS";
    default: return "NONE";
  }
}

// =====================================================
// TASK 5: EVENT QUEUE
// Queue policy: discard oldest if full; count losses.
// =====================================================
void addEvent(FaultID id, const char* code,
              const char* message) {
  if (queueCount == QUEUE_SIZE) {
    queueHead = (queueHead + 1) % QUEUE_SIZE;
    queueCount--;
    droppedEvents++;
  }

  Event &e = queue[queueTail];

  e.timestamp = millis() - bootTime;
  e.fault = (int)id;

  strncpy(e.code, code, sizeof(e.code) - 1);
  e.code[sizeof(e.code) - 1] = '\0';

  strncpy(e.message, message, sizeof(e.message) - 1);
  e.message[sizeof(e.message) - 1] = '\0';

  queueTail = (queueTail + 1) % QUEUE_SIZE;
  queueCount++;
  telemetryDirty = true;
}

void logFault(FaultID id, const char* message) {
  faultCount++;

  Serial.printf("[%lu ms] FAULT %s: %s\n",
                millis() - bootTime,
                faultName(id), message);

  char text[64];
  snprintf(text, sizeof(text), "%s: %s",
           faultName(id), message);

  addEvent(id, "bms_fault", text);
}

// =====================================================
// TASK 4: STATE TRANSITIONS AND LOGGING
// =====================================================
void changeState(BMSState next, FaultID fault) {
  if (next == state) return;

  BMSState previous = state;

  Serial.printf("[%lu ms] STATE %s -> %s, fault=%s\n",
                millis() - bootTime,
                stateName(previous), stateName(next),
                faultName(fault));

  char message[64];
  snprintf(message, sizeof(message), "%s -> %s, %s",
           stateName(previous), stateName(next),
           faultName(fault));

  addEvent(fault, "bms_state", message);

  state = next;
  stateSince = millis();
  telemetryDirty = true;

  if (next == FAILSAFE || next == SHUTDOWN) {
    faultScreen = true;
    latchedFault = fault;
  }
}

// =====================================================
// TASK 1: READ CELLS AND ANALYZE BATTERY
// =====================================================
void analyzeBattery(unsigned long now,
                    BMSState &proposed,
                    FaultID &detected) {
  lowest = 99;
  highest = 0;
  average = 0;

  bool warning = false;
  bool critical = false;
  bool severe = false;

  detected = NO_FAULT;

  for (int i = 0; i < NUM_CELLS; i++) {
    float v = analogRead(cellPins[i]) * 3.3 / 4095.0;

    // Fault injection for testing.
    if (i == frozenCell && previousV[i] >= 0) {
      v = previousV[i];
      critical = true;
      detected = FROZEN_SENSOR;
    }

    if (i == invalidCell) {
      v = 4.00;  // Simulated out-of-range sensor reading
    }

    cellV[i] = v;

    if (v < lowest) lowest = v;
    if (v > highest) highest = v;
    average += v;

    if (now >= 2000) {
      if (v < SEVERE_LOW) {
        severe = true;
        critical = true;
        detected = SEVERE_UNDERVOLTAGE;
      } else if (v < LOW_VOLTAGE) {
        critical = true;
        warning = true;
        if (detected == NO_FAULT) detected = LOW_CELL;
      }

      if (v > MAX_VOLTAGE) {
        critical = true;
        detected = OVERVOLTAGE;
      }

      if (previousV[i] >= 1.0 && v >= 1.0 &&
          fabsf(v - previousV[i]) > JUMP_LIMIT) {
        critical = true;
        detected = SUDDEN_JUMP;
      }
    }

    previousV[i] = v;
  }

  average /= NUM_CELLS;
  imbalance = highest - lowest;

  // Adaptive threshold: dischargeRate is a demonstration input.
  thresholdV = 0.10 + dischargeRate * 0.05;
  thresholdV = constrain(thresholdV, MIN_THRESHOLD, MAX_THRESHOLD);

  if (now >= 2000) {
    if (imbalance > thresholdV) warning = true;

    if (imbalance > CRITICAL_IMBALANCE) {
      critical = true;
      detected = CELL_IMBALANCE;
    }
  }

  // Trend tracks imbalance, not average voltage.
  if (previousImbalance >= 0) {
    if (imbalance > previousImbalance + 0.02) {
      strcpy(trend, "Increasing");
    } else if (imbalance < previousImbalance - 0.02) {
      strcpy(trend, "Decreasing");
    } else {
      strcpy(trend, "Stable");
    }
  }

  previousImbalance = imbalance;

  // Clear thresholds provide basic hysteresis.
  if (state == FAILSAFE && !critical &&
      imbalance > CRITICAL_IMBALANCE - 0.05) {
    critical = true;
  }

  if (severe) {
    proposed = SHUTDOWN;
    if (detected == NO_FAULT) detected = SEVERE_UNDERVOLTAGE;
  } else if (critical) {
    proposed = FAILSAFE;
    if (detected == NO_FAULT) detected = CELL_IMBALANCE;
  } else if (warning) {
    proposed = DEGRADED;
    if (detected == NO_FAULT) detected = CELL_IMBALANCE;
  } else {
    proposed = NORMAL;
  }

  criticalNow = critical || severe;
}

// =====================================================
// TASK 2: SOFTWARE RELAY, DEBOUNCE AND RECOVERY
// =====================================================
void updateProtection(unsigned long now,
                      BMSState proposed,
                      FaultID detected) {
  if (detected != activeFault && detected != NO_FAULT) {
    logFault(detected, "Battery monitor detected a fault");
  }

  activeFault = detected;
  changeState(proposed, detected);

  if (state == FAILSAFE || state == SHUTDOWN) {
    safeTimer = 0;

    if (faultTimer == 0) faultTimer = now;

    if (!relayOpen && now - faultTimer >= DEBOUNCE_MS) {
      relayOpen = true;

      Serial.println("Software relay OPEN (simulated)");
      addEvent(activeFault, "bms_fault",
               "Software relay OPEN (simulated)");
      telemetryDirty = true;
    }
  } else {
    faultTimer = 0;

    if (relayOpen) {
      if (safeTimer == 0) safeTimer = now;

      if (now - safeTimer >= RECOVERY_MS) {
        relayOpen = false;
        safeTimer = 0;

        Serial.println("Software relay CONNECTED after recovery");
        addEvent(NO_FAULT, "bms_recovery",
                 "Software relay reconnected");

        // Keep the fault screen until command C.
        telemetryDirty = true;
      }
    } else {
      safeTimer = 0;
    }
  }
}

// =====================================================
// TASK 3: UPDATE ONLY CHANGED LCD LINES
// =====================================================
void lcdLine(int row, const char* text) {
  char line[17];
  snprintf(line, sizeof(line), "%-16.16s", text);

  char* old = row == 0 ? oldLine0 : oldLine1;

  if (strcmp(line, old) == 0) return;

  lcd.setCursor(0, row);
  lcd.print(line);
  strcpy(old, line);
}

void updateLCD(unsigned long now) {
  if (now - pageTimer >= PAGE_MS) {
    pageTimer = now;
    page = (page + 1) % 3;
  }

  if (now - lcdTimer < LCD_REFRESH_MS) return;
  lcdTimer = now;

  char line0[32], line1[32];

  if (faultScreen) {
    snprintf(line0, sizeof(line0), "BMS FAULT LATCH");
    snprintf(line1, sizeof(line1), "%s",
             relayOpen ? "Relay: OPEN" : faultName(latchedFault));
  } else if (page == 0) {
    snprintf(line0, sizeof(line0), "BMS %s", stateName(state));
    snprintf(line1, sizeof(line1), "Average %.2fV", average);
  } else if (page == 1) {
    snprintf(line0, sizeof(line0), "Low %.2f Hi %.2f",
             lowest, highest);
    snprintf(line1, sizeof(line1), "Imbal %.0fmV",
             imbalance * 1000);
  } else {
    snprintf(line0, sizeof(line0), "Trend %s", trend);
    snprintf(line1, sizeof(line1), "Relay %s",
             relayOpen ? "OPEN" : "CONNECTED");
  }

  lcdLine(0, line0);
  lcdLine(1, line1);
}

// =====================================================
// LED STATUS
// =====================================================
void updateLEDs(unsigned long now) {
  if (relayOpen) {
    if (now - ledTimer >= 500) {
      ledTimer = now;
      ledOn = !ledOn;
    }

    digitalWrite(redLED, ledOn);
    digitalWrite(yellowLED, LOW);
    digitalWrite(greenLED, LOW);
  } else if (state == FAILSAFE || state == SHUTDOWN) {
    digitalWrite(redLED, HIGH);
    digitalWrite(yellowLED, LOW);
    digitalWrite(greenLED, LOW);
  } else if (state == DEGRADED) {
    digitalWrite(redLED, LOW);
    digitalWrite(yellowLED, HIGH);
    digitalWrite(greenLED, LOW);
  } else {
    digitalWrite(redLED, LOW);
    digitalWrite(yellowLED, LOW);
    digitalWrite(greenLED, HIGH);
  }
}

// =====================================================
// TASK 6: RISK AND MAINTENANCE RECOMMENDATION
// =====================================================
int calculateRisk() {
  int risk = 0;

  if (state == DEGRADED) risk = 25;
  if (state == FAILSAFE) risk = 65;
  if (state == SHUTDOWN) risk = 90;

  if (thresholdV > 0 && imbalance > thresholdV) {
    risk += (int)((imbalance / thresholdV) * 8);
  }

  risk += min((int)faultCount, 10);

  if (socPercent < 20) risk += 10;

  return constrain(risk, 0, 100);
}

const char* recommendation() {
  if (state == SHUTDOWN) return "Inspect urgently";
  if (state == FAILSAFE) return "Check cells/sensor";
  if (imbalance > thresholdV) return "Balance cells";
  if (faultCount >= 5) return "Review fault history";
  return "No action indicated";
}

// =====================================================
// TASK 5 AND 6: BLYNK TELEMETRY
// =====================================================
void sendTelemetry(unsigned long now) {
  if (!Blynk.connected()) return;

  // Event-driven update plus a 10-second heartbeat.
  if (!telemetryDirty && now - telemetryTimer < 10000) return;

  telemetryTimer = now;
  telemetryDirty = false;

  Blynk.virtualWrite(V0, cellV[0]);
  Blynk.virtualWrite(V1, cellV[1]);
  Blynk.virtualWrite(V2, cellV[2]);
  Blynk.virtualWrite(V3, cellV[3]);
  Blynk.virtualWrite(V4, average);
  Blynk.virtualWrite(V5, imbalance * 1000);
  Blynk.virtualWrite(V6, calculateRisk());
  Blynk.virtualWrite(V7, stateName(state));
  Blynk.virtualWrite(V8, WiFi.RSSI());
  Blynk.virtualWrite(V9, faultScreen ? 1 : 0);
  Blynk.virtualWrite(V10, (now - bootTime) / 1000);
  Blynk.virtualWrite(V11, trend);
  Blynk.virtualWrite(V12, thresholdV * 1000);
  Blynk.virtualWrite(V13, relayOpen ? "OPEN (SIM)" : "CONNECTED (SIM)");
  Blynk.virtualWrite(V14, lowest);
  Blynk.virtualWrite(V15, highest);
  Blynk.virtualWrite(V16, queueCount);
  Blynk.virtualWrite(V17, faultCount);
  Blynk.virtualWrite(V18, recommendation());
  Blynk.virtualWrite(V19, WiFi.status() == WL_CONNECTED ? "ONLINE" : "OFFLINE");
  Blynk.virtualWrite(V20, droppedEvents);
  Blynk.virtualWrite(V21, socPercent);
}

// Events are sent FIFO, two per loop to limit work per iteration.
void processEvents() {
  if (!Blynk.connected()) return;

  int sent = 0;

  while (queueCount > 0 && sent < 2) {
    Event &e = queue[queueHead];

    char message[100];
    snprintf(message, sizeof(message), "t=%lu fault=%s %s",
             e.timestamp, faultName((FaultID)e.fault), e.message);

    Blynk.logEvent(e.code, message);

    queueHead = (queueHead + 1) % QUEUE_SIZE;
    queueCount--;
    sent++;
    telemetryDirty = true;
  }
}

// =====================================================
// NON-BLOCKING SERIAL COMMANDS
// F1-F4: freeze simulated sensor
// I1-I4: inject invalid voltage
// N: stop injection
// C: clear fault screen only when safe
// H: help
// =====================================================
void handleCommand(char* cmd) {
  if (strlen(cmd) == 2 && cmd[0] == 'F' &&
      cmd[1] >= '1' && cmd[1] <= '4') {
    frozenCell = cmd[1] - '1';
    invalidCell = -1;
    Serial.println("Frozen sensor test enabled");
    return;
  }

  if (strlen(cmd) == 2 && cmd[0] == 'I' &&
      cmd[1] >= '1' && cmd[1] <= '4') {
    invalidCell = cmd[1] - '1';
    frozenCell = -1;
    Serial.println("Invalid voltage test enabled");
    return;
  }

  if (strcmp(cmd, "N") == 0) {
    frozenCell = -1;
    invalidCell = -1;
    Serial.println("Fault injection stopped; wait for recovery");
    return;
  }

  if (strcmp(cmd, "C") == 0) {
    if (!relayOpen && state <= DEGRADED && !criticalNow) {
      faultScreen = false;
      latchedFault = NO_FAULT;
      oldLine0[0] = '\0';
      oldLine1[0] = '\0';
      telemetryDirty = true;
      Serial.println("Fault screen cleared");
      addEvent(NO_FAULT, "bms_recovery", "Fault screen cleared");
    } else {
      Serial.println("Cannot clear: fault still active");
    }
    return;
  }

  if (strcmp(cmd, "H") == 0) {
    Serial.println("F1-F4 freeze; I1-I4 invalid voltage; N stop; C clear when safe; H help");
    return;
  }

  Serial.println("Unknown command. Enter H for help.");
}

void readSerial() {
  while (Serial.available() > 0) {
    char c = Serial.read();

    if (c == '\r') continue;

    if (c == '\n') {
      serialBuffer[serialLength] = '\0';
      if (serialLength > 0) handleCommand(serialBuffer);
      serialLength = 0;
    } else if (serialLength < (int)sizeof(serialBuffer) - 1) {
      serialBuffer[serialLength++] = c;
    } else {
      serialLength = 0;
    }
  }
}

// =====================================================
// SETUP
// =====================================================
void setup() {
  Serial.begin(115200);
  bootTime = millis();

  pinMode(redLED, OUTPUT);
  pinMode(yellowLED, OUTPUT);
  pinMode(greenLED, OUTPUT);

  analogReadResolution(12);

  Wire.begin(22, 21);
  lcd.init();
  lcd.backlight();

  lcdLine(0, "BMS Starting");
  lcdLine(1, "Connecting WiFi");

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, pass);

  Blynk.config(BLYNK_AUTH_TOKEN);

  Serial.println("ESP32 BMS started");
  Serial.println("Software relay only; no physical relay feedback.");
  Serial.println("Commands: F1-F4, I1-I4, N, C, H");
}

// =====================================================
// MAIN LOOP
// =====================================================
void loop() {
  unsigned long now = millis();

  readSerial();

  // Wi-Fi reconnect timer
  if (WiFi.status() != WL_CONNECTED &&
      now - wifiTimer >= 5000) {
    wifiTimer = now;
    WiFi.begin(ssid, pass);
  }

  bool wifiNow = WiFi.status() == WL_CONNECTED;

  if (wifiNow != wifiWasConnected) {
    wifiWasConnected = wifiNow;
    telemetryDirty = true;

    if (wifiNow) {
      Serial.printf("WiFi connected, RSSI %d dBm\n", WiFi.RSSI());
      addEvent(NO_FAULT, "bms_state", "WiFi connected");
    } else {
      Serial.println("WiFi disconnected");
      addEvent(WIFI_LOSS, "bms_fault", "WiFi disconnected");
    }
  }

  // Short connection attempt; retry later rather than waiting 20 seconds.
  if (wifiNow && !Blynk.connected() &&
      now - blynkTimer >= 5000) {
    blynkTimer = now;
    Blynk.connect(0);
  }

  if (Blynk.connected()) {
    Blynk.run();
    processEvents();
  }

  // Sample cells
  if (now - sampleTimer >= 250) {
    sampleTimer = now;

    BMSState proposed;
    FaultID detected;

    analyzeBattery(now - bootTime, proposed, detected);
    updateProtection(now, proposed, detected);

    telemetryDirty = true;
  }

  updateLEDs(now);
  updateLCD(now);
  sendTelemetry(now);

  if (now - statusTimer >= 1000) {
    statusTimer = now;

    Serial.printf(
      "State:%s Low:%.2f High:%.2f Avg:%.2f Imbalance:%.0fmV "
      "Trend:%s Relay:%s Risk:%d Queue:%d Dropped:%lu\n",
      stateName(state), lowest, highest, average,
      imbalance * 1000, trend,
      relayOpen ? "OPEN" : "CONNECTED",
      calculateRisk(), queueCount, droppedEvents
    );
  }
}
