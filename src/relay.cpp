#include "relay.h"
#include <ArduinoJson.h>

static const uint8_t RELAY_PIN = 26;
static const uint8_t TIMER_PIN = 27;
static const unsigned long TIMER_DEBOUNCE_MS = 50;
static volatile bool relayCut = false;
static volatile int timerState = 0;

void relayBegin() {
  // ตั้งระดับก่อนเปลี่ยนเป็น output กัน relay กระตุกตอนบูต
  digitalWrite(RELAY_PIN, LOW);
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, LOW);

  pinMode(TIMER_PIN, INPUT_PULLUP);
  delay(5); // รอระดับจาก pull-up นิ่ง
  timerState = digitalRead(TIMER_PIN);
}

void relaySetCut(bool cut) {
  digitalWrite(RELAY_PIN, cut ? HIGH : LOW);
  relayCut = cut;
  Serial.println(cut ? "🔴 Relay: CUT (ตัดไฟระบบ)" : "🟢 Relay: RUN (ระบบเดินปกติ)");
}

bool relayIsCut() { return relayCut; }

int timerLevel() { return timerState; }

static void printTimer() {
  Serial.println(timerState ? "⏱️ Timer: 1 (หน้าสัมผัสเปิด = นับครบ)"
                            : "⏱️ Timer: 0 (หน้าสัมผัสปิด = ไม่มีไฟ/กำลังนับ)");
}

// รับค่าใหม่เมื่อระดับคงที่ครบเวลา debounce เท่านั้น
static void pollTimer() {
  static int lastRaw = timerState;
  static unsigned long changedAt = millis();
  int raw = digitalRead(TIMER_PIN);
  if (raw != lastRaw) {
    lastRaw = raw;
    changedAt = millis();
  } else if (raw != timerState && millis() - changedAt >= TIMER_DEBOUNCE_MS) {
    timerState = raw;
    printTimer();
  }
}

static void relayTask(void*) {
  String line;
  printTimer(); // แสดงค่าเริ่มต้นตอนบูต
  for (;;) {
    pollTimer();
    while (Serial.available()) {
      char ch = Serial.read();
      if (ch != '\n' && ch != '\r') {
        if (line.length() < 32) line += ch;
        continue;
      }
      line.trim();
      line.toLowerCase();
      if (line == "cut") relaySetCut(true);
      else if (line == "run") relaySetCut(false);
      else if (line == "status") {
        Serial.println(relayCut ? "Relay: CUT" : "Relay: RUN");
        printTimer();
      }
      else if (line.length() > 0) Serial.println("คำสั่ง: cut | run | status");
      line = "";
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

void relayStartTask() {
  xTaskCreate(relayTask, "relayTask", 4096, nullptr, 1, nullptr);
}

bool relayHandleRpc(const String& msg, bool allowed, String& reply) {
  StaticJsonDocument<256> doc;
  if (deserializeJson(doc, msg)) return false;

  const char* method = doc["method"] | "";
  bool isSet = strcmp(method, "setRelay") == 0;
  if (!isSet && strcmp(method, "getRelay") != 0) return false;

  if (!allowed) {
    reply = "{\"error\":\"relay not available on this station\"}";
    return true;
  }
  if (isSet) {
    // รับเฉพาะ true/false ค่าแบบอื่นไม่เดา เพราะเป็นการตัดไฟจริง
    if (!doc["params"].is<bool>()) {
      reply = "{\"error\":\"params must be true or false\"}";
      return true;
    }
    relaySetCut(doc["params"].as<bool>());
  }
  reply = relayCut ? "true" : "false";
  return true;
}
