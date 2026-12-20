#include "relay.h"
#include <ArduinoJson.h>
#include <Preferences.h>

static const uint8_t RELAY_PIN = 26;
static const uint8_t INPUT_PIN = 25;
static const uint8_t TIMER_PIN = 27;
static const uint8_t BOOT_PIN = 0;                    // ปุ่ม BOOT บนบอร์ด
static const unsigned long WIFI_RESET_HOLD_MS = 3000;
static const uint32_t WIFI_RESET_MAGIC = 0x3F1E7E5E;
RTC_NOINIT_ATTR static uint32_t wifiResetMarker;      // คงอยู่ข้าม ESP.restart()
static const unsigned long TIMER_DEBOUNCE_MS = 50;
static volatile bool relayCut = false;
static volatile int timerState = 0;
static volatile int magneticState = 0;

static portMUX_TYPE windowMux = portMUX_INITIALIZER_UNLOCKED;
static bool windowOpen = false;
static uint32_t windowSeq = 0;
static unsigned long windowOpenedMs = 0;

static void openWindow() {
  portENTER_CRITICAL(&windowMux);
  windowOpen = true;
  windowSeq++;
  windowOpenedMs = millis();
  portEXIT_CRITICAL(&windowMux);
}

static bool closeWindow() {
  portENTER_CRITICAL(&windowMux);
  bool wasOpen = windowOpen;
  windowOpen = false;
  portEXIT_CRITICAL(&windowMux);
  return wasOpen;
}

bool pumpWindow(uint32_t& seq, unsigned long& openedMs) {
  portENTER_CRITICAL(&windowMux);
  bool open = windowOpen;
  seq = windowSeq;
  openedMs = windowOpenedMs;
  portEXIT_CRITICAL(&windowMux);
  return open;
}

// ===== บันทึกการเปลี่ยนสถานะ =====
static const size_t EVENT_CAP = 200;
static const uint32_t EVENT_SETTLE_MS = 200; // timer กับ magnetic เปลี่ยนห่างกันราว 20 ms ให้รวมเป็นรายการเดียว
static portMUX_TYPE eventMux = portMUX_INITIALIZER_UNLOCKED;
static PumpEvent events[EVENT_CAP];
static size_t eventHead = 0, eventCount = 0; // head = รายการเก่าสุด
static uint32_t eventSeq = 0;

static void pushEvent(uint32_t ms, uint8_t timer, uint8_t magnetic, bool cut) {
  portENTER_CRITICAL(&eventMux);
  if (eventCount == EVENT_CAP) {
    eventHead = (eventHead + 1) % EVENT_CAP;
    eventCount--;
  }
  PumpEvent& e = events[(eventHead + eventCount) % EVENT_CAP];
  e.seq = ++eventSeq;
  e.ms = ms;
  e.epochMs = 0;
  e.timer = timer;
  e.magnetic = magnetic;
  e.cut = cut;
  eventCount++;
  portEXIT_CRITICAL(&eventMux);
}

size_t pumpEventsPeek(PumpEvent* out, size_t max, int64_t nowEpochMs) {
  portENTER_CRITICAL(&eventMux);
  uint32_t nowMs = millis();
  size_t n = eventCount < max ? eventCount : max;
  for (size_t i = 0; i < n; i++) {
    PumpEvent& e = events[(eventHead + i) % EVENT_CAP];
    if (e.epochMs == 0) e.epochMs = nowEpochMs - (int64_t)(uint32_t)(nowMs - e.ms);
    out[i] = e;
  }
  portEXIT_CRITICAL(&eventMux);
  return n;
}

void pumpEventsDrop(uint32_t upToSeq) {
  portENTER_CRITICAL(&eventMux);
  while (eventCount > 0 && events[eventHead].seq <= upToSeq) {
    eventHead = (eventHead + 1) % EVENT_CAP;
    eventCount--;
  }
  portEXIT_CRITICAL(&eventMux);
}

size_t pumpEventsCount() {
  portENTER_CRITICAL(&eventMux);
  size_t n = eventCount;
  portEXIT_CRITICAL(&eventMux);
  return n;
}

// เทียบกับสถานะที่บันทึกล่าสุด ครอบคลุมการสั่ง relay จากทุกทาง (ThingsBoard, Serial)
static void pollEvents() {
  static int lastState = -1; // -1 = ยังไม่เคยบันทึก
  static bool changing = false;
  static uint32_t changedAt = 0;
  uint8_t t = timerState, m = magneticState;
  bool cut = relayCut;
  int state = t | (m << 1) | (cut ? 4 : 0);
  if (state == lastState) {
    changing = false;
  } else if (!changing) {
    changing = true;
    changedAt = millis();
  } else if (millis() - changedAt >= EVENT_SETTLE_MS) {
    pushEvent(changedAt, t, m, cut);
    lastState = state;
    changing = false;
  }
}

static int readTimerState() {
  return digitalRead(TIMER_PIN) == LOW ? 1 : 0;
}

// จำคำสั่งล่าสุดข้ามการรีสตาร์ท: ปั๊มที่ถูกสั่งตัดไฟไว้ต้องไม่กลับมาเดินเองหลังบอร์ดรีบูต
static bool loadCut() {
  Preferences p;
  if (!p.begin("relay", true)) return false; // ยังไม่เคยสั่ง
  bool cut = p.getBool("cut", false);
  p.end();
  return cut;
}

static void saveCut(bool cut) {
  Preferences p;
  if (!p.begin("relay", false) || p.putBool("cut", cut) == 0)
    Serial.println("❌ Relay: บันทึกสถานะไม่ได้ หลังรีสตาร์ทอาจไม่ตรงกับที่สั่ง");
  p.end();
}

void relayBegin() {
  relayCut = loadCut();
  // ตั้งระดับก่อนเปลี่ยนเป็น output กัน relay กระตุกตอนบูต
  digitalWrite(RELAY_PIN, relayCut ? HIGH : LOW);
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, relayCut ? HIGH : LOW);

  pinMode(INPUT_PIN, INPUT_PULLUP);
  pinMode(TIMER_PIN, INPUT_PULLUP);
  pinMode(BOOT_PIN, INPUT_PULLUP);
  delay(5); // รอระดับจาก pull-up นิ่ง
  timerState = readTimerState();
  magneticState = digitalRead(INPUT_PIN) == LOW ? 1 : 0;
  // บูตกลางช่วงที่ timer นับอยู่ (เช่น ไฟดับแล้วกลับมา): นับเวลารอจากตอนบูต
  if (!relayCut && magneticState == 0 && timerState == 1) openWindow();
}

void relaySetCut(bool cut) {
  bool changed = cut != relayCut;
  relayCut = cut; // ตั้งก่อนตัดไฟ เพื่อไม่ให้ magnetic ที่ปล่อยเพราะไฟดับเปิดช่วงวัด
  digitalWrite(RELAY_PIN, cut ? HIGH : LOW);
  if (cut) closeWindow(); // จ่ายไฟคืนแล้วรอรอบปั๊มถัดไปจึงวัด
  if (changed) saveCut(cut);
  Serial.println(cut ? "🔴 Relay: CUT (ตัดไฟระบบ)" : "🟢 Relay: RUN (ระบบเดินปกติ)");
}

bool relayIsCut() { return relayCut; }

int timerLevel() { return timerState; }

int magneticLevel() { return magneticState; }

static void printTimer() {
  Serial.println(timerState ? "⏱️ Timer: 1 (หน้าสัมผัสปิด, GPIO LOW)"
                            : "⏱️ Timer: 0 (หน้าสัมผัสเปิด, GPIO HIGH)");
}

static void printMagnetic() {
  Serial.println(magneticState ? "Magnetic: 1 (หน้าสัมผัสปิด, GPIO LOW)"
                               : "Magnetic: 0 (หน้าสัมผัสเปิด, GPIO HIGH)");
}

// เรียกเมื่อ timer หรือ magnetic เปลี่ยนเท่านั้น: หลังจ่ายไฟคืนจึงรอรอบปั๊มถัดไปก่อนวัด
static void updateWindow() {
  if (!relayCut && magneticState == 0 && timerState == 1) {
    openWindow();
    Serial.println("▶️ เปิดช่วงวัด (magnetic = 0, timer = 1)");
  } else if (closeWindow()) {
    Serial.println("⏹️ ปิดช่วงวัด");
  }
}

static void pollMagnetic() {
  static int lastRaw = magneticState;
  static unsigned long changedAt = millis();
  int raw = digitalRead(INPUT_PIN) == LOW ? 1 : 0;
  if (raw != lastRaw) {
    lastRaw = raw;
    changedAt = millis();
  } else if (raw != magneticState && millis() - changedAt >= TIMER_DEBOUNCE_MS) {
    magneticState = raw;
    printMagnetic();
    updateWindow();
  }
}

// รับค่าใหม่เมื่อระดับคงที่ครบเวลา debounce เท่านั้น
static void pollTimer() {
  static int lastRaw = timerState;
  static unsigned long changedAt = millis();
  int raw = readTimerState();
  if (raw != lastRaw) {
    lastRaw = raw;
    changedAt = millis();
  } else if (raw != timerState && millis() - changedAt >= TIMER_DEBOUNCE_MS) {
    timerState = raw;
    printTimer();
    updateWindow();
  }
}

static void requestWifiReset() {
  Serial.println("📶 รีสตาร์ทเข้าหน้าตั้งค่า WiFi...");
  wifiResetMarker = WIFI_RESET_MAGIC;
  delay(200);
  ESP.restart();
}

bool consumeWifiResetRequest() {
  bool requested = wifiResetMarker == WIFI_RESET_MAGIC;
  wifiResetMarker = 0;
  return requested;
}

// กดค้างครบเวลาจึงล้าง กันกดโดนแป๊บเดียว
static void pollBootButton() {
  static unsigned long pressedAt = 0;
  if (digitalRead(BOOT_PIN) == LOW) {
    if (pressedAt == 0) pressedAt = millis() | 1;
    else if (millis() - pressedAt >= WIFI_RESET_HOLD_MS) requestWifiReset();
  } else {
    pressedAt = 0;
  }
}

static void relayTask(void*) {
  String line;
  printTimer(); // แสดงค่าเริ่มต้นตอนบูต
  printMagnetic();
  for (;;) {
    pollTimer();
    pollMagnetic();
    pollBootButton();
    pollEvents();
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
        printMagnetic();
        printTimer();
        uint32_t seq;
        unsigned long openedMs;
        if (pumpWindow(seq, openedMs))
          Serial.printf("ช่วงวัด #%u เปิดมาแล้ว %lu วินาที\n", (unsigned)seq, (millis() - openedMs) / 1000UL);
        else
          Serial.println("ช่วงวัด: ปิด");
      }
      else if (line == "wifireset") requestWifiReset();
      else if (line.length() > 0) Serial.println("คำสั่ง: cut | run | status | wifireset");
      line = "";
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

void relayStartTask() {
  xTaskCreate(relayTask, "relayTask", 6144, nullptr, 1, nullptr);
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
