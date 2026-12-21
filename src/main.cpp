#include <Arduino.h>
#include <atomic>
#include <mutex>
#include <Wire.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <WiFiManager.h>
#include <IOXESP32_4-20mA_Receiver.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <WiFiClientSecure.h>
#include <time.h>
#include <sys/time.h>
#include <esp_task_wdt.h>
#include <esp_idf_version.h>
#include <esp_ota_ops.h>
#include "supabase_root_ca.h"
#include "relay.h"

// ===== Global Variables =====
Preferences  preferences;
char         tb_token[40]    = "";
char         device_type[10] = "pre"; // "pre" หรือ "post" — ตั้งค่าผ่าน WiFiManager
String       current_version = "1.9.5"; // ส่ง firmware version เข้า Supabase ด้วย

Receiver4_20 sensor_ph(&Wire, 0x44);
Receiver4_20 sensor_do(&Wire, 0x45);
bool  ph_ready = false, do_ready = false;

struct Reading {
  bool  phOk = false, doOk = false; // อ่านค่าสำเร็จหรือไม่
  float ph = 0, dov = 0;
  bool any() const { return phOk || doOk; }
};

// ค่าที่รอส่ง: ส่งด้วย ts = readingSlot จนกว่าจะสำเร็จ หรือมีค่าใหม่ (readingSeq เปลี่ยน) มาแทน
Reading  reading;
time_t   readingSlot = 0;
uint32_t readingSeq  = 0;

const char*  mqtt_server = "thingsboard.lesyslab.com";
const char*  supabase_url = "https://fgxfduyzrxxtkyyvlzoy.supabase.co/functions/v1/ingest";
const char*  supabase_pump_url = "https://fgxfduyzrxxtkyyvlzoy.supabase.co/functions/v1/ingest-pump";
const char*  ntp_server_1 = "pool.ntp.org";
const char*  ntp_server_2 = "time.google.com";
const time_t TELEMETRY_INTERVAL_SECONDS = 600;
// บ่อ pre เก็บค่าช่องละ 30 นาที (ทั้งรอบปั๊มต้องไม่เกิน 30 นาที) ต้องหารด้วย 600 ลงตัว ไม่งั้น Edge Function ไม่รับ
const time_t PRE_INTERVAL_SECONDS = 1800;
// บ่อ pre: วัดรอบปั๊มละครั้ง หลัง magnetic = 0 ไปแล้ว PRE_SETTLE_MS ถ้า timer ยังไม่เป็น 1
// env test กำหนดค่าเองผ่าน build_flags เพื่อทดสอบกับรอบปั๊มสั้นๆ ได้
#ifndef PRE_SETTLE_MS_CFG
#define PRE_SETTLE_MS_CFG 300000UL // 5 นาที: รอน้ำและหัววัดนิ่ง
#endif
#ifndef PRE_SAMPLES_CFG
#define PRE_SAMPLES_CFG 5          // อ่านหลายครั้งแล้วเฉลี่ยเป็นค่าเดียว
#endif
#ifndef PRE_SAMPLE_GAP_MS_CFG
#define PRE_SAMPLE_GAP_MS_CFG 2000UL
#endif
const unsigned long PRE_SETTLE_MS      = PRE_SETTLE_MS_CFG;
const int           PRE_SAMPLES        = PRE_SAMPLES_CFG;
const unsigned long PRE_SAMPLE_GAP_MS  = PRE_SAMPLE_GAP_MS_CFG;
const time_t        SUPABASE_MAX_AGE_S = 23 * 3600; // Edge Function ปฏิเสธค่าที่เก่ากว่า 24 ชม.
const time_t MIN_VALID_EPOCH = 1700000000; // 2023-11-14; rejects unsynchronized RTC values
const uint32_t      WDT_TIMEOUT_SECONDS  = 90;          // รีบูตอัตโนมัติถ้า loop ค้างเกิน 90 วินาที
const uint32_t      WDT_SETUP_SECONDS    = 900;         // เพดานเวลาของ setup() (รวมหน้าตั้งค่า WiFi)
const uint32_t      WDT_OTA_SECONDS      = 600;         // เพดานเวลาดาวน์โหลด/แฟลช OTA
const unsigned long OFFLINE_RESTART_MS   = 1200000UL;   // 20 นาที: WiFi/ThingsBoard หลุดต่อเนื่องให้รีสตาร์ท
const unsigned long TB_ONLY_RESTART_MS   = 21600000UL;  // 6 ชม.: ThingsBoard ล่มแต่ Supabase ยังส่งได้ ไม่ต้องรีสตาร์ทถี่
const unsigned long SUPABASE_ALIVE_MS    = 1800000UL;   // 30 นาที: Supabase เพิ่งส่งสำเร็จ ถือว่าเน็ตปกติ
const unsigned long PRE_SUPABASE_ALIVE_MS = 4500000UL;  // 75 นาที: pre ส่งทุก 30 นาที จึงเผื่อไว้สองรอบ
const unsigned long NO_DELIVERY_RESTART_MS = 7200000UL; // 2 ชม.: ไม่มีข้อมูลออกเลยทุกทาง (เช่น NTP ไม่ซิงค์, MQTT หลุดๆ ติดๆ)
const unsigned long SCHEDULED_RESTART_MS = 604800000UL; // 7 วัน: รีสตาร์ทล้าง RAM หลังส่งข้อมูลเสร็จ
const size_t        MIN_CONTIGUOUS_HEAP  = 45000;       // ขั้นต่ำที่พอเปิด TLS ได้อย่างปลอดภัย
const uint32_t      OTA_RUNNING_MAGIC    = 0x07A0B007;
RTC_NOINIT_ATTR uint32_t ota_marker;                    // ค่าคงอยู่ข้ามการรีบูตของ Watchdog: ใช้จับว่ารอบก่อนค้างคา OTA
bool                relay_state_sent     = false;       // ส่งสถานะ relay ให้ ThingsBoard แล้วหรือยัง
std::atomic<bool>   ota_requested{false};       // แยกการเช็ก OTA ออกจาก mqttCallback
unsigned long       lastDeliveryMs       = 0;           // ส่งสำเร็จล่าสุด (ทางใดก็ได้)
unsigned long       lastSupabaseOkMs     = 0;           // Supabase ตอบ 2xx ล่าสุด (0 = ยังไม่เคย)
WiFiClient   espClient;
PubSubClient client(espClient);

// PubSubClient shares one buffer across loop(), subscribe() and publish().
// The callback runs synchronously under this lock and must not re-lock it.
static std::mutex mqttMutex;
using MqttLock = std::lock_guard<std::mutex>;
static bool mqttWorkerStarted = false;
static uint32_t mqttSessions = 0, relayRequests = 0, replyFailures = 0;
static bool reportDiagnostics = true;

static bool mqttConnected() {
  MqttLock lock(mqttMutex);
  return client.connected();
}

static bool publishReading(const char* payload) {
  MqttLock lock(mqttMutex);
  return client.publish("v1/devices/me/telemetry", payload);
}

static void restartWithMqttStopped() {
  MqttLock lock(mqttMutex);
  if (client.connected()) client.disconnect();
  delay(500);
  ESP.restart();
}

String version_url = "";
String update_url  = "";

// ---------------------------------------------------------
// ค่า Calibration แยกตามบ่อ
// สูตร: Error = (m * current) - c
// แก้ตรงนี้เมื่อรู้ค่าจากการวัดจริง
// ---------------------------------------------------------
float pre_m  = 0.008125, pre_c  = 0.0325;
float post_m = 0.008125, post_c = 0.0325;

// ===== Calibration =====
float calculateError(float current, float m, float c) {
  return (m * current) - c;
}

// ===== Watchdog =====
// ตั้งเพดานเวลาใหม่และเริ่มนับใหม่ เรียกซ้ำได้ — ไม่มีช่วงไหนที่บอร์ดทำงานโดยไม่มี Watchdog
void setWatchdog(uint32_t seconds) {
#if ESP_IDF_VERSION_MAJOR >= 5
  esp_task_wdt_config_t cfg = {
    .timeout_ms = seconds * 1000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  if (esp_task_wdt_reconfigure(&cfg) == ESP_ERR_INVALID_STATE) esp_task_wdt_init(&cfg);
#else
  esp_task_wdt_init(seconds, true);
#endif
  if (esp_task_wdt_status(NULL) != ESP_OK) esp_task_wdt_add(NULL);
  esp_task_wdt_reset();
}

// ===== OTA =====
String checkGitHubVersion() {
  if (WiFi.status() != WL_CONNECTED) return "";
  WiFiClientSecure sc;
  sc.setInsecure();
  sc.setHandshakeTimeout(8); // กันค้างเกิน MQTT keepAlive (ค่าเริ่มต้น 120 วินาที)
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(8000);
  if (!http.begin(sc, version_url)) return "";
  String ver = "";
  if (http.GET() == HTTP_CODE_OK) { ver = http.getString(); ver.trim(); }
  http.end();
  return ver;
}

void doUpdate(const String& ver, bool allowRepeat) {
  WiFiClientSecure sc;
  sc.setInsecure();
  sc.setHandshakeTimeout(15);
  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  httpUpdate.rebootOnUpdate(false); // ต้องจดเวอร์ชันลง NVS ก่อนรีบูต
  Serial.println("🚀 Starting OTA Update...");
  // ขยายเวลา Watchdog แทนการถอดออก: ถ้าเน็ตหยดมาทีละน้อย Update จะเริ่มนับเวลารอใหม่ทุกครั้งและค้างได้ไม่จำกัด
  setWatchdog(WDT_OTA_SECONDS);
  ota_marker = OTA_RUNNING_MAGIC;
  bool updated = httpUpdate.update(sc, update_url) == HTTP_UPDATE_OK;
  ota_marker = 0;
  if (updated) {
    if (preferences.putString("ota_ver", ver) > 0 || allowRepeat) {
      delay(500);
      ESP.restart();
    }
    // จดเวอร์ชันไม่ได้ = กันแฟลชวนไม่ได้ ให้ใช้เฟิร์มแวร์เดิมต่อ แล้วลองใหม่รอบ 24 ชม.
    esp_ota_set_boot_partition(esp_ota_get_running_partition());
    Serial.println("❌ NVS write failed; keeping current firmware");
  } else {
    Serial.println("❌ OTA failed: " + httpUpdate.getLastErrorString());
  }
  setWatchdog(WDT_TIMEOUT_SECONDS);
}

// allowRepeat: ยอมให้แฟลชเวอร์ชันเป้าหมายเดิมซ้ำ (ใช้เฉพาะรอบ 24 ชม.)
// ถ้าไฟล์ใน release ไม่ตรงกับ *_version.txt การแฟลชซ้ำตอนบูตจะวน แฟลช → รีบูต → แฟลช ไม่รู้จบ
void checkAndUpdate(bool allowRepeat = false) {
#ifdef DISABLE_OTA
  Serial.println("OTA disabled (test build)");
#else
  setWatchdog(WDT_TIMEOUT_SECONDS); // ตอนบูตใช้เพดานสั้นเหมือนใน loop ไม่ใช่ 15 นาทีของ setup
  ota_marker = OTA_RUNNING_MAGIC;
  String ver = checkGitHubVersion();
  ota_marker = 0;
  esp_task_wdt_reset();
  // อ่านไฟล์เวอร์ชันไม่สำเร็จจะได้ค่าว่าง ต้องไม่ถือว่าเป็นเวอร์ชันใหม่
  if (ver.length() == 0) return;
  if (ver == current_version) {
    if (preferences.isKey("ota_ver")) preferences.remove("ota_ver");
    return;
  }
  if (!allowRepeat && preferences.isKey("ota_ver") && preferences.getString("ota_ver") == ver) {
    Serial.println("⚠️ OTA skipped: already flashed for " + ver + " but still running " + current_version);
    return;
  }
  // Stop accepting power commands while flashing and rebooting.
  MqttLock lock(mqttMutex);
  if (client.connected()) client.disconnect();
  doUpdate(ver, allowRepeat);
#endif
}

// ===== MQTT Callback =====
bool isPreStation();

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  // คัดลอก topic/payload ก่อน เพราะ publish() ใช้บัฟเฟอร์เดียวกันและจะเขียนทับ
  String replyTopic = topic;
  String msg = "";
  for (unsigned int i = 0; i < length; i++) msg += (char)payload[i];

  // ตัด/จ่ายไฟปั๊ม: ใช้ได้เฉพาะบ่อ pre ที่มี relay
  String reply;
  if (relayHandleRpc(msg, isPreStation(), reply)) {
    ++relayRequests;
    reportDiagnostics = true;
    replyTopic.replace("/request/", "/response/");
    bool sent = client.publish(replyTopic.c_str(), reply.c_str());
    Serial.printf("Relay RPC %s: %s (%s)\n", replyTopic.c_str(), reply.c_str(),
                  sent ? "published" : "publish failed");
    // Never replay a power command if its reply failed.
    if (!sent) {
      ++replyFailures;
      client.disconnect();
    }
    return;
  }
  if (msg.indexOf("OTA") >= 0) {
    // ตั้ง flag ไปรันใน loop() แทน ไม่เปิด TLS ซ้อนใน MQTT callback
    ota_requested = true;
  } else {
    Serial.printf("Unrecognized or invalid RPC on %s\n", replyTopic.c_str());
  }
}

// ===== NTP / aligned telemetry time =====
bool isTimeSynchronized() {
  return time(nullptr) >= MIN_VALID_EPOCH;
}

time_t alignedTelemetrySlot() {
  time_t now = time(nullptr);
  return (now / TELEMETRY_INTERVAL_SECONDS) * TELEMETRY_INTERVAL_SECONDS;
}

// ===== MQTT Reconnect (มี throttle 5 วินาที) =====
static unsigned long lastSubscribe = 0;

// PubSubClient reports the SUBSCRIBE write, not the broker's SUBACK.
static bool subscribeRpc() {
  if (!client.subscribe("v1/devices/me/rpc/request/+")) {
    Serial.println("RPC subscribe send failed; reconnecting");
    client.disconnect();
    return false;
  }
  lastSubscribe = millis();
  return true;
}

void reconnect() {
  if (WiFi.status() != WL_CONNECTED || strlen(tb_token) < 5) return;

  // throttle ป้องกันวิ่งทุก loop
  static unsigned long lastReconnect = 0;
  if (millis() - lastReconnect < 5000) return;
  lastReconnect = millis();

  if (client.connected()) return;

  uint64_t mac = ESP.getEfuseMac();
  char mqttClientId[64];
  snprintf(mqttClientId, sizeof(mqttClientId), "ESP32_Wastewater_%s_%04X%08X",
           device_type, (uint16_t)(mac >> 32), (uint32_t)mac);

  Serial.print("🔌 Connecting MQTT as ");
  Serial.print(mqttClientId);
  Serial.print("...");
  if (client.connect(mqttClientId, tb_token, NULL)) {
    Serial.println(" ✅ Connected");
    if (!subscribeRpc()) return;
    String attr = "{\"firmware_version\":\"" + current_version + "\",\"device_type\":\"" + String(device_type) + "\"}";
    client.publish("v1/devices/me/attributes", attr.c_str());
    ++mqttSessions;
    reportDiagnostics = true;
    relay_state_sent = false; // สถานะ relay อาจเปลี่ยนตอนออฟไลน์
  } else {
    Serial.println(" ❌ failed rc=" + String(client.state()));
  }
}

// Called by the pre worker, or by loop() on post / if task allocation failed.
static void serviceMqtt() {
  MqttLock lock(mqttMutex);
  if (WiFi.status() != WL_CONNECTED) {
    if (client.connected()) client.disconnect();
    return;
  }
  if (!client.connected()) reconnect();
  if (!client.connected()) return;
  if (!client.loop()) {
    Serial.printf("MQTT lost, state=%d\n", client.state());
    return;
  }
  if (!isPreStation() || !client.connected()) return;

  // Refresh the same subscription without reconnecting or replaying any RPC.
  if (millis() - lastSubscribe >= 300000UL && !subscribeRpc()) return;

  // ===== สถานะ relay (pre) =====
  // ส่งเมื่อเปลี่ยนหรือต่อใหม่ รวมถึงตอนสั่งทาง Serial: attribute = ค่าปัจจุบัน, telemetry = ประวัติ
  static bool relayCutSent = false;
  if (!relay_state_sent || relayCutSent != relayIsCut()) {
    bool cut = relayIsCut();
    const char* state = cut ? "{\"relay_cut\":true}" : "{\"relay_cut\":false}";
    if (client.publish("v1/devices/me/attributes", state) &&
        client.publish("v1/devices/me/telemetry", state)) {
      relayCutSent = cut;
      relay_state_sent = true;
    }
  }

  // Counters reset at boot. A successful publish only means a local socket write.
  static unsigned long lastReport = 0;
  if (reportDiagnostics || millis() - lastReport >= 60000UL) {
    lastReport = millis();
    reportDiagnostics = false;
    char status[192];
    snprintf(status, sizeof(status),
             R"({"board_uptime_s":%lu,"mqtt_sessions":%u,"relay_rpc_count":%u,"relay_reply_failures":%u,"relay_cut":%s})",
             millis() / 1000UL, (unsigned)mqttSessions, (unsigned)relayRequests,
             (unsigned)replyFailures, relayIsCut() ? "true" : "false");
    if (!client.publish("v1/devices/me/attributes", status)) {
      Serial.println("MQTT diagnostics write failed; reconnecting");
      client.disconnect();
    }
  }
}

static void mqttTask(void*) {
  for (;;) {
    serviceMqtt();
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// กระแสนอกช่วงนี้แปลว่าสายขาด/ไม่มีไฟเลี้ยง/ลัดวงจร ไม่ใช่ค่าน้ำจริง
// โมดูลอิ่มตัวที่ราว 20.51 mA (raw 32767) เกณฑ์บนจึงต้องต่ำกว่านั้น
bool isLoopCurrentValid(float mA) {
  return mA >= 3.6f && mA <= 20.5f;
}

// ===== Read Sensors (ทั้งสองบ่ออ่านทั้ง pH และ DO) =====
Reading readSensors() {
  Reading r;

#ifdef SIMULATE_SENSORS
  // บอร์ดสำรองที่ไม่มีเซนเซอร์: ค่าจำลอง ใช้เฉพาะ env test
  r.ph  = 7.0f + random(-50, 51) / 100.0f;
  r.dov = 5.0f + random(-100, 101) / 100.0f;
  r.phOk = r.doOk = true;
  Serial.printf("🧪 SIMULATED pH: %.2f DO: %.2f\n", r.ph, r.dov);
  return r;
#endif

  // เลือกค่า calibration ตามบ่อ
  float m = (strcmp(device_type, "post") == 0) ? post_m : pre_m;
  float c = (strcmp(device_type, "post") == 0) ? post_c : pre_c;

  // อ่าน pH
  if (!ph_ready) ph_ready = sensor_ph.begin();
  if (ph_ready && sensor_ph.measure()) {
    float mA = sensor_ph.current();
    if (isLoopCurrentValid(mA)) {
      float raw  = constrain(mA, 4.0, 20.0);
      float corr = raw + calculateError(raw, m, c);
      // ค่า calibration ดันค่าเกินช่วงได้เล็กน้อยที่ 20 mA ซึ่ง Supabase จะปฏิเสธ
      r.ph       = constrain(((corr - 4.0) / 16.0) * 14.0, 0.0, 14.0);
      r.phOk     = true;
      Serial.printf("pH: %.2f (I=%.3f mA)\n", r.ph, corr);
    } else {
      Serial.printf("❌ pH loop current out of range (I=%.3f mA)\n", mA);
    }
  } else {
    ph_ready = false; // รีเซ็ตให้เรียก begin() ใหม่รอบหน้ากรณีเซนเซอร์ไฟตก
    Serial.println("❌ pH read error");
  }

  // อ่าน DO
  if (!do_ready) do_ready = sensor_do.begin();
  if (do_ready && sensor_do.measure()) {
    float mA = sensor_do.current();
    if (isLoopCurrentValid(mA)) {
      float raw  = constrain(mA, 4.0, 20.0);
      float corr = raw + calculateError(raw, m, c);
      r.dov      = constrain(((corr - 4.0) / 16.0) * 20.0, 0.0, 20.0);
      r.doOk     = true;
      Serial.printf("DO: %.2f mg/L (I=%.3f mA)\n", r.dov, corr);
    } else {
      Serial.printf("❌ DO loop current out of range (I=%.3f mA)\n", mA);
    }
  } else {
    do_ready = false; // รีเซ็ตให้เรียก begin() ใหม่รอบหน้ากรณีเซนเซอร์ไฟตก
    Serial.println("❌ DO read error");
  }

  // อ่านไม่ได้ทั้งคู่: บัส I2C อาจค้าง ให้เริ่มบัสใหม่ก่อนรอบหน้า
  if (!ph_ready && !do_ready) {
    Wire.end();
    Wire.begin();
  }
  return r;
}

// บ่อ pre: อ่านหลายครั้งแล้วเฉลี่ยแยกแต่ละช่อง ช่องที่อ่านไม่ได้เลยจะไม่ส่ง
Reading readSensorsAveraged(int samples, unsigned long gapMs, uint32_t cycle) {
  float phSum = 0, doSum = 0;
  int   phN = 0, doN = 0;
  for (int i = 0; i < samples; i++) {
    if (i > 0) {
      esp_task_wdt_reset();
      unsigned long start = millis();
      while (millis() - start < gapMs) {
        if (!mqttWorkerStarted) serviceMqtt();
        if (relayIsCut()) return Reading{};
        delay(10);
      }
    }
    uint32_t activeCycle;
    unsigned long opened;
    if (relayIsCut() || !pumpWindow(activeCycle, opened) || activeCycle != cycle)
      return Reading{};
    Reading one = readSensors();
    if (relayIsCut() || !pumpWindow(activeCycle, opened) || activeCycle != cycle)
      return Reading{};
    if (one.phOk) { phSum += one.ph;  phN++; }
    if (one.doOk) { doSum += one.dov; doN++; }
  }
  Reading r;
  r.phOk = phN > 0;
  r.doOk = doN > 0;
  if (r.phOk) r.ph  = phSum / phN;
  if (r.doOk) r.dov = doSum / doN;
  Serial.printf("📊 เฉลี่ย %d ครั้ง: pH %s (%d) DO %s (%d)\n", samples,
                r.phOk ? String(r.ph, 2).c_str() : "-", phN,
                r.doOk ? String(r.dov, 2).c_str() : "-", doN);
  return r;
}

bool isPreStation() {
  return strcmp(device_type, "pre") == 0;
}



// ===== Supabase =====
// คืน true เมื่อไม่ต้องลองส่งรอบนี้อีก (สำเร็จ หรือถูกปฏิเสธแบบที่ส่งซ้ำก็ไม่ผ่าน)
bool sendToSupabase(time_t slot) {
  StaticJsonDocument<256> doc;
  doc["ts"]          = (uint64_t)slot * 1000ULL;
  doc["device_type"] = device_type;
  // Edge Function ต้องรับฟิลด์นี้ก่อนปล่อย OTA: ถ้าตอบ 400 จะไม่ส่งซ้ำและข้อมูลรอบนั้นหาย
  doc["version"]     = current_version;
  if (reading.phOk) doc["ph"] = reading.ph;
  if (reading.doOk) doc["do"] = reading.dov;
  String body;
  serializeJson(doc, body);

  WiFiClientSecure sc;
  sc.setCACert(SUPABASE_ROOT_CA);
  sc.setHandshakeTimeout(8); // วินาที (ค่าเริ่มต้น 120)
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(8000);
  if (!http.begin(sc, supabase_url)) return false;
  http.addHeader("Content-Type", "application/json");
  http.addHeader("x-device-token", tb_token);
  int code = http.POST(body);
  http.end();

  Serial.printf("☁️ Supabase HTTP %d\n", code);
  if (code >= 200 && code < 300) lastDeliveryMs = lastSupabaseOkMs = millis();
  return code >= 200 && code < 500 && code != 408 && code != 429;
}

// ส่งสถานะปั๊มชุดเก่าสุดที่ค้างอยู่ คืนจำนวน ms ที่ต้องรอก่อนส่งครั้งถัดไป
unsigned long sendPumpEvents() {
  const size_t BATCH = 20;
  PumpEvent batch[BATCH];
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  size_t n = pumpEventsPeek(batch, BATCH, (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000);
  if (n == 0) return 60000;

  DynamicJsonDocument doc(3072);
  doc["device_type"] = device_type;
  JsonArray arr = doc.createNestedArray("events");
  for (size_t i = 0; i < n; i++) {
    JsonObject e = arr.createNestedObject();
    e["ts"]        = batch[i].epochMs;
    e["timer"]     = batch[i].timer;
    e["magnetic"]  = batch[i].magnetic;
    e["relay_cut"] = batch[i].cut;
  }
  if (doc.overflowed()) { Serial.println("❌ Pump events: JSON overflow"); return 300000; }
  String body;
  serializeJson(doc, body);

  WiFiClientSecure sc;
  sc.setCACert(SUPABASE_ROOT_CA);
  sc.setHandshakeTimeout(8);
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(8000);
  if (!http.begin(sc, supabase_pump_url)) return 60000;
  http.addHeader("Content-Type", "application/json");
  http.addHeader("x-device-token", tb_token);
  int code = http.POST(body);
  http.end();
  Serial.printf("☁️ Pump events x%u HTTP %d\n", (unsigned)n, code);

  // 400 = ทุกรายการในชุดนี้ใช้ไม่ได้ ส่งซ้ำก็ไม่ผ่าน ทิ้งเพื่อไม่ให้ขวางรายการถัดไป
  if ((code >= 200 && code < 300) || code == 400) {
    pumpEventsDrop(batch[n - 1].seq);
    return pumpEventsCount() >= BATCH ? 5000 : 60000;
  }
  // 4xx อื่น เช่น 404 (ยังไม่ deploy) หรือ 401: เก็บรายการไว้ แต่ลองห่างขึ้น
  return code >= 400 && code < 500 ? 300000 : 60000;
}

// ===== ค่าจากหน้าตั้งค่า =====
String cleanToken(const char* value) {
  String v = value;
  v.trim(); // ช่องว่างที่ติดมาตอนคัดลอกทำให้ ThingsBoard ปฏิเสธ
  return v;
}

String cleanDeviceType(const char* value) {
  String v = value;
  v.trim();
  v.toLowerCase();
  return v;
}

bool isDeviceTypeValid(const String& type) {
  return type == "pre" || type == "post";
}

// ===== Setup =====
void setup() {
  Serial.begin(115200);
  relayBegin();
  relayStartTask();
  setWatchdog(WDT_SETUP_SECONDS); // คุมตั้งแต่บูต: WiFiManager/TLS ตอนบูตก็ค้างได้
  Wire.begin();

#ifdef SIMULATE_SENSORS
  // แยก namespace กันค่าจำลองหลุดไปใช้ token ของบ่อจริงที่อาจค้างอยู่ในบอร์ด
  preferences.begin("ww-test", false);
#else
  preferences.begin("wastewater", false);
#endif
  String saved_token = preferences.getString("token", "");
  String saved_type  = preferences.getString("device_type", "pre");
  saved_token.toCharArray(tb_token, 40);
  saved_type.toCharArray(device_type, 10);

  // WiFiManager — ใส่ token และ device_type ตอนเชื่อม WiFi ครั้งแรก
  WiFiManager wm;
  WiFiManagerParameter custom_token("token", "ThingsBoard Token", tb_token, 40);
  WiFiManagerParameter custom_type("dtype", "pre / post", device_type, 10);
  wm.addParameter(&custom_token);
  wm.addParameter(&custom_type);

  String chipId = String((uint32_t)ESP.getEfuseMac(), HEX);
  chipId.toUpperCase();
  String apName = "Wastewater-" + chipId;

  // ไฟกระพริบแล้วเราเตอร์ยังไม่พร้อม: รอหน้าตั้งค่า 3 นาทีแล้วรีสตาร์ทลองใหม่ ไม่ค้างถาวร
  wm.setConfigPortalTimeout(180);
  // ต่อครั้งเดียวไม่ติดบ่อย (วัดได้ราว 1 ใน 3 ของการบูต) จึงลองซ้ำก่อนเปิดหน้าตั้งค่า
  wm.setConnectRetries(6);
  wm.setConnectTimeout(15);
  if (consumeWifiResetRequest()) {
    // เปิดหน้าตั้งค่าทันทีโดยไม่ล้าง WiFi เดิม (resetSettings ล้างไม่ออกบน core นี้)
    // บันทึก WiFi ใหม่แล้วจะใช้แทนอันเดิม ถ้าหมดเวลาโดยไม่ได้ตั้ง จะรีสตาร์ทกลับไปใช้ WiFi เดิม
    Serial.println("📶 WiFi reset requested: opening config portal");
    wm.setBreakAfterConfig(true);
    if (!wm.startConfigPortal(apName.c_str()) && WiFi.status() != WL_CONNECTED) {
      delay(3000); ESP.restart();
    }
  } else if (!wm.autoConnect(apName.c_str())) { delay(3000); ESP.restart(); }

  // WiFi ต่อได้แต่ไม่มี token หรือชนิดบ่อผิด: เปิดหน้าตั้งค่าให้แก้ เพราะแก้จากระยะไกลไม่ได้
  // (ไม่มี token จะรีสตาร์ทวนทุก 20 นาที ส่วนชนิดบ่อผิดจะส่ง Supabase และ OTA ไม่ได้)
  if (cleanToken(custom_token.getValue()).length() < 5 ||
      !isDeviceTypeValid(cleanDeviceType(custom_type.getValue()))) {
    esp_task_wdt_reset();
    wm.setBreakAfterConfig(true);
    wm.startConfigPortal(apName.c_str());
  }
  esp_task_wdt_reset();

  // ปิด Modem Sleep ลดปัญหาเราเตอร์เตะเมื่อเปิดใช้งานต่อเนื่องระยะยาว
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);

  // บันทึกค่าถ้าเปลี่ยน แล้ว restart
  String new_token = cleanToken(custom_token.getValue());
  String new_type  = cleanDeviceType(custom_type.getValue());
  // พิมพ์ผิดแล้วไม่แก้: ใช้ค่าที่เคยบันทึกไว้ แต่ถ้ายังไม่เคยบันทึกจะไม่เดาให้ (กันข้อมูลปนบ่อ)
  // และจะถามใหม่ทุกครั้งที่บูต
  if (!isDeviceTypeValid(new_type) && preferences.isKey("device_type") && isDeviceTypeValid(saved_type)) {
    new_type = saved_type;
  }
  if (new_token != saved_token || new_type != saved_type) {
    preferences.putString("token", new_token);
    preferences.putString("device_type", new_type);
    // รีสตาร์ทเฉพาะเมื่อบันทึกลงจริง ถ้า NVS เขียนไม่ได้จะรีสตาร์ทวนไม่รู้จบ
    if (preferences.getString("token", "") == new_token &&
        preferences.getString("device_type", "pre") == new_type) {
      delay(1000); ESP.restart();
    }
    Serial.println("❌ NVS write failed; using new settings without saving");
    new_token.toCharArray(tb_token, sizeof(tb_token));
    new_type.toCharArray(device_type, sizeof(device_type));
  }

  // บอร์ดที่ย้ายจาก pre ไปเป็น post: ล้างคำสั่งตัดไฟเก่า เพราะบ่อ post สั่งคืนจาก ThingsBoard ไม่ได้
  if (!isPreStation() && relayIsCut()) relaySetCut(false);

  // สร้าง URL OTA ตาม device_type
  version_url = "https://raw.githubusercontent.com/kittikhun002/wastewater/main/" + String(device_type) + "_version.txt";
  update_url  = "https://github.com/kittikhun002/wastewater/releases/latest/download/" + String(device_type) + "_firmware.bin";

  Serial.println("\n===========================");
  Serial.println("🚀 Wastewater V" + current_version);
  Serial.println("📍 บ่อ: " + String(device_type));
  if (isPreStation())
    Serial.printf("⏳ รอ %lu วินาทีหลังเปิดช่วงวัด แล้วอ่าน %d ครั้ง ห่างกัน %lu ms\n",
                  PRE_SETTLE_MS / 1000UL, PRE_SAMPLES, PRE_SAMPLE_GAP_MS);
  Serial.println("===========================");

  // UTC epoch time is shared by both boards; timezone is intentionally zero.
  configTime(0, 0, ntp_server_1, ntp_server_2);
  Serial.print("🕒 Synchronizing NTP");
  unsigned long ntpWaitStart = millis();
  while (!isTimeSynchronized() && millis() - ntpWaitStart < 15000) {
    Serial.print(".");
    delay(500);
  }
  Serial.println(isTimeSynchronized() ? " ✅ Synchronized" : " ⚠️ Pending (will retry in background)");

  client.setServer(mqtt_server, 1883);
  client.setKeepAlive(60);
  if (isPreStation()) {
    client.setSocketTimeout(5);
    if (!client.setBufferSize(512)) Serial.println("MQTT using default buffer");
  }
  client.setCallback(mqttCallback);

  // เช็ก OTA ตอนเปิดเครื่อง ยกเว้นรอบก่อนค้างคา OTA: ข้ามหนึ่งครั้งเพื่อให้ได้วัดและส่งข้อมูลก่อน
  bool otaHungLastBoot = ota_marker == OTA_RUNNING_MAGIC;
  ota_marker = 0;
  if (otaHungLastBoot) Serial.println("⚠️ Previous OTA hung; skipping boot OTA check once");
  else if (WiFi.status() == WL_CONNECTED) checkAndUpdate();

  // จบ setup แล้ว ลดเพดาน Watchdog เหลือค่าปกติของ loop
  setWatchdog(WDT_TIMEOUT_SECONDS);
  lastDeliveryMs = millis();
  if (isPreStation()) {
    mqttWorkerStarted = xTaskCreate(mqttTask, "mqtt", 8192, nullptr, 1, nullptr) == pdPASS;
    if (!mqttWorkerStarted) Serial.println("MQTT task unavailable; polling in loop");
  }
}

// ===== Loop =====
void loop() {
  esp_task_wdt_reset();

  // รันคำสั่ง OTA ที่ได้รับจาก RPC นอก mqttCallback
  if (ota_requested.exchange(false)) {
    checkAndUpdate();
  }

  // กู้คืน WiFi เมื่อหลุดต่อเนื่องเกิน 30 วินาที (ให้ auto-reconnect ภายในลองก่อน)
  static unsigned long lastWifiReconnect = millis();
  if (WiFi.status() == WL_CONNECTED) {
    lastWifiReconnect = millis();
  } else if (millis() - lastWifiReconnect > 30000) {
    lastWifiReconnect = millis();
    Serial.println("📶 WiFi disconnected; reconnecting...");
    WiFi.disconnect();
    WiFi.reconnect();
  }

  // 🛡️ ตัวแปรเก็บเวลาตอนที่เน็ต/ThingsBoard หลุด
  static unsigned long tbOfflineStartTime = millis();
  static bool otaCheckedWhileOffline = false;

  if (!mqttWorkerStarted) serviceMqtt();
  if (!mqttConnected()) {
    unsigned long offlineDuration = millis() - tbOfflineStartTime;
    // 🛡️ ถ้า ThingsBoard หลุดติดต่อกันเกิน 10 นาที ให้เช็กอัปเดตฉุกเฉินบน Git 1 ครั้ง
    if (!otaCheckedWhileOffline && offlineDuration > 600000) {
      otaCheckedWhileOffline = true;
      if (WiFi.status() == WL_CONNECTED) {
        Serial.println("⚠️ ThingsBoard หลุดเกิน 10 นาที! กำลังเช็กอัปเดตฉุกเฉินบน Git...");
        checkAndUpdate();
      }
    }
    // 🛡️ ถ้าหลุดต่อเนื่องเกิน 20 นาที (รวมกรณี WiFi/TCP/DNS ค้าง) ให้รีสตาร์ทกู้คืนระบบ
    // แต่ถ้า Supabase ยังส่งได้ แปลว่าเน็ตปกติและ ThingsBoard ล่มเอง รีสตาร์ทถี่ไม่ช่วยอะไร
    bool supabaseAlive = lastSupabaseOkMs != 0 && 
        millis() - lastSupabaseOkMs < (isPreStation() ? PRE_SUPABASE_ALIVE_MS : SUPABASE_ALIVE_MS);
    if (offlineDuration > (supabaseAlive ? TB_ONLY_RESTART_MS : OFFLINE_RESTART_MS)) {
      Serial.printf("🔄 ออฟไลน์ต่อเนื่อง %lu นาที! กำลังรีสตาร์ทบอร์ด...\n", offlineDuration / 60000UL);
      restartWithMqttStopped();
    }
  } else {
    tbOfflineStartTime = millis(); // ถ้ายืนยันว่ายังเชื่อมต่ออยู่ ให้รีเซ็ตเวลาทิ้งไปเรื่อยๆ
    otaCheckedWhileOffline = false;
  }

  // หลังไฟดับถ้า WiFi มาแล้วแต่ NTP ยังไม่ซิงค์ ให้เร่งขอเวลาใหม่ทุก 60 วินาที
  static unsigned long lastNtpRetry = 0;
  if (!isTimeSynchronized() && WiFi.status() == WL_CONNECTED && millis() - lastNtpRetry > 60000) {
    lastNtpRetry = millis();
    configTime(0, 0, ntp_server_1, ntp_server_2);
  }

  // ===== วัดค่า =====
  // post: วัด 1 ครั้งต่อช่อง 10 นาที (UTC) เหมือนเดิม
  // pre:  วัดรอบปั๊มละครั้ง หลังเปิดช่วงวัดแล้ว PRE_SETTLE_MS โดย ts ปัดลงเป็นช่อง 30 นาที
  static uint32_t lastCycleSeq = 0;   // pre: รอบปั๊มล่าสุดที่จัดการแล้ว (วัดแล้วหรือข้าม)
  bool preCycleWaiting = false;       // pre: ช่วงวัดเปิดอยู่และยังไม่ได้วัด
  if (isTimeSynchronized()) {
    time_t slot = alignedTelemetrySlot();
    if (!isPreStation()) {
      if (slot > readingSlot) {
        reading = readSensors();
        readingSlot = slot;
        readingSeq++;
      }
    } else {
      uint32_t seq;
      unsigned long openedMs;
      if (pumpWindow(seq, openedMs) && seq != lastCycleSeq) {
        preCycleWaiting = true;
        if (millis() - openedMs >= PRE_SETTLE_MS) {
          lastCycleSeq = seq;
          slot -= slot % PRE_INTERVAL_SECONDS;
          preCycleWaiting = false;
          if (slot == readingSlot) {
            // รอบปั๊มสั้นกว่า 30 นาทีจนมีสองรอบในช่องเดียว: เก็บรอบแรกไว้
            Serial.println("⏭️ ช่องนี้มีค่าแล้ว ข้ามรอบปั๊มนี้");
          } else {
            Serial.printf("🧪 รอบปั๊ม #%u: วัดค่า\n", (unsigned)seq);
            Reading r = readSensorsAveraged(PRE_SAMPLES, PRE_SAMPLE_GAP_MS, seq);
            esp_task_wdt_reset();
            if (r.any()) {
              reading = r;
              readingSlot = slot;
              readingSeq++;
            }
          }
        }
      }
    }
  }

  // ===== ส่ง ThingsBoard =====
  static uint32_t tbSentSeq = 0;
  static time_t lastHeartbeatSlot = 0;
  static unsigned long lastPublishTry = 0;
  if (mqttConnected() && millis() - lastPublishTry >= 5000) {
    time_t ts = 0;
    bool withValues = false;
    if (readingSeq != tbSentSeq) {
      ts = readingSlot;
      withValues = true;
    } else if (isPreStation() && isTimeSynchronized() && alignedTelemetrySlot() > lastHeartbeatSlot &&
               alignedTelemetrySlot() > readingSlot) {
      // pre ไม่มีค่าในช่องนี้ (ยังไม่ถึงรอบปั๊ม): ส่งแค่ version/device_type ให้รู้ว่ายังออนไลน์
      ts = alignedTelemetrySlot();
    }
    if (ts > 0) {
      lastPublishTry = millis();
      StaticJsonDocument<384> doc;
      doc["ts"] = (uint64_t)ts * 1000ULL;
      JsonObject values = doc.createNestedObject("values");
      values["version"]     = current_version;
      values["device_type"] = device_type;

      // ใช้ Key มาตรฐาน "ph" และ "do" ตรงๆ เลย
      if (withValues && reading.phOk) values["ph"] = reading.ph;
      if (withValues && reading.doOk) values["do"] = reading.dov;

      char payload[384];
      serializeJson(doc, payload, sizeof(payload));
      if (publishReading(payload)) {
        if (withValues) tbSentSeq = readingSeq;
        if (ts > lastHeartbeatSlot) lastHeartbeatSlot = ts; // ts ของค่า pre อาจเก่ากว่า heartbeat ล่าสุด
        lastDeliveryMs = millis();
        Serial.println("📤 Sent: " + String(payload));
      } else {
        Serial.println("❌ Telemetry publish failed; will retry");
      }
    }
  }

  // ส่ง Supabase แยกจาก ThingsBoard: ทางหนึ่งล่มอีกทางยังส่งได้ ลองใหม่ทุก 60 วินาทีจนกว่าจะมีค่าใหม่มาแทน
  static uint32_t sbSentSeq = 0;
  static uint32_t sbTrySeq = 0;
  static unsigned long lastSupabaseTry = 0;
  if (readingSeq != sbSentSeq) {
    if (!reading.any() || time(nullptr) - readingSlot > SUPABASE_MAX_AGE_S) {
      sbSentSeq = readingSeq; // ไม่มีค่าให้ส่ง หรือเก่าจน Edge Function ไม่รับแล้ว
    } else if (WiFi.status() == WL_CONNECTED && strlen(tb_token) >= 5 &&
               (sbTrySeq != readingSeq || millis() - lastSupabaseTry > 60000)) {
      sbTrySeq = readingSeq;
      esp_task_wdt_reset();
      if (sendToSupabase(readingSlot)) sbSentSeq = readingSeq;
      if (!mqttWorkerStarted) serviceMqtt();
      lastSupabaseTry = millis();
      esp_task_wdt_reset();
    }
  }

  // สถานะปั๊มของบ่อ pre: รวมส่งทุก 1 นาที ให้ค่า pH/DO ที่ค้างอยู่ไปก่อน
  static unsigned long lastPumpSend = 0;
  static unsigned long pumpSendWait = 60000;
  if (isPreStation() && isTimeSynchronized() && WiFi.status() == WL_CONNECTED && strlen(tb_token) >= 5 &&
      millis() - lastPumpSend >= pumpSendWait && pumpEventsCount() > 0) {
    esp_task_wdt_reset();
    if (!mqttWorkerStarted) serviceMqtt();
    pumpSendWait = sendPumpEvents();
    lastPumpSend = millis();
    esp_task_wdt_reset();
  }

  // ไม่มีข้อมูลออกเลยแม้การเชื่อมต่อจะดูปกติ ให้รีสตาร์ทกู้คืน
  if (millis() - lastDeliveryMs > NO_DELIVERY_RESTART_MS) {
    Serial.println("🔄 ไม่มีข้อมูลส่งสำเร็จเกิน 2 ชม.! กำลังรีสตาร์ทบอร์ด...");
    restartWithMqttStopped();
  }

  // เช็ก OTA ปกติทุก 24 ชม. (ทำงานอิสระ ไม่สนว่า ThingsBoard จะหลุดหรือไม่)
  static unsigned long lastOtaCheck = 0;
  if (millis() - lastOtaCheck > 86400000) {
    lastOtaCheck = millis();
    checkAndUpdate(true);
  }

  // รีสตาร์ทล้าง RAM ทุก 7 วัน (หลังส่งทั้ง TB + Supabase เสร็จ) หรือเมื่อ Heap แตกเหลือน้อยเกินไป (ไม่ต้องรอ Supabase เพราะ TLS อาจล้มเหลวจาก Heap ไม่พอ)
  // ไม่รีสตาร์ทระหว่างรอวัดรอบปั๊ม เพราะค่ารอบนั้นจะหาย
  // pre อาจยังไม่มีรอบปั๊มเลย จึงไม่ต้องรอให้มีค่าก่อน
  bool tbDone = (readingSeq > 0 || isPreStation()) && tbSentSeq == readingSeq && !preCycleWaiting;
  bool supabaseDoneOrSkipped = sbSentSeq == readingSeq || millis() >= SCHEDULED_RESTART_MS + 600000UL;
  bool scheduledDue = tbDone && supabaseDoneOrSkipped && millis() >= SCHEDULED_RESTART_MS;
  bool lowHeapDue   = tbDone && millis() > 1800000UL && ESP.getMaxAllocHeap() < MIN_CONTIGUOUS_HEAP;
  if (scheduledDue || lowHeapDue) {
    Serial.printf("🧹 %s restart (uptime=%lu s, maxAlloc=%u)\n",
                  lowHeapDue ? "Low-heap" : "Scheduled",
                  millis() / 1000UL, (unsigned)ESP.getMaxAllocHeap());
    restartWithMqttStopped();
  }

  delay(10);
}
