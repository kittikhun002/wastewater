#include <Arduino.h>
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
#include <esp_task_wdt.h>
#include <esp_idf_version.h>
#include "supabase_root_ca.h"

// ===== Global Variables =====
Preferences  preferences;
char         tb_token[40]    = "";
char         device_type[10] = "pre"; // "pre" หรือ "post" — ตั้งค่าผ่าน WiFiManager
String       current_version = "1.8.4"; // ส่งข้อมูลเข้า Supabase ควบคู่กับ ThingsBoard

Receiver4_20 sensor_ph(&Wire, 0x44);
Receiver4_20 sensor_do(&Wire, 0x45);
bool  ph_ready = false, do_ready = false;
bool  ph_valid = false, do_valid = false; // อ่านค่าสำเร็จในรอบล่าสุดหรือไม่
float phValue  = 0,     doValue  = 0;

const char*  mqtt_server = "thingsboard.lesyslab.com";
const char*  supabase_url = "https://fgxfduyzrxxtkyyvlzoy.supabase.co/functions/v1/ingest";
const char*  ntp_server_1 = "pool.ntp.org";
const char*  ntp_server_2 = "time.google.com";
const time_t TELEMETRY_INTERVAL_SECONDS = 600;
const time_t MIN_VALID_EPOCH = 1700000000; // 2023-11-14; rejects unsynchronized RTC values
const uint32_t      WDT_TIMEOUT_SECONDS  = 90;          // รีบูตอัตโนมัติถ้า loop ค้างเกิน 90 วินาที
const unsigned long OFFLINE_RESTART_MS   = 1200000UL;   // 20 นาที: WiFi/ThingsBoard หลุดต่อเนื่องให้รีสตาร์ท
const unsigned long SCHEDULED_RESTART_MS = 604800000UL; // 7 วัน: รีสตาร์ทล้าง RAM หลังส่งข้อมูลเสร็จ
const size_t        MIN_CONTIGUOUS_HEAP  = 45000;       // ขั้นต่ำที่พอเปิด TLS ได้อย่างปลอดภัย
bool                ota_requested        = false;       // แยกการเช็ก OTA ออกจาก mqttCallback
bool                wdt_enabled          = false;       // สถานะการเปิดใช้ Hardware Watchdog
WiFiClient   espClient;
PubSubClient client(espClient);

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

void doUpdate() {
  WiFiClientSecure sc;
  sc.setInsecure();
  sc.setHandshakeTimeout(15);
  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  Serial.println("🚀 Starting OTA Update...");
  // ถอด Watchdog ชั่วคราวระหว่างดาวน์โหลด/แฟลชเฟิร์มแวร์ ป้องกันรีบูตกลางคันถ้าเน็ตช้า
  if (wdt_enabled) esp_task_wdt_delete(NULL);
  httpUpdate.update(sc, update_url);
  // ถ้า OTA ไม่สำเร็จและกลับมาทำงานต่อ ให้เปิด Watchdog กลับคืน
  if (wdt_enabled) esp_task_wdt_add(NULL);
}

void checkAndUpdate() {
#ifdef DISABLE_OTA
  Serial.println("OTA disabled (test build)");
#else
  String ver = checkGitHubVersion();
  // อ่านไฟล์เวอร์ชันไม่สำเร็จจะได้ค่าว่าง ต้องไม่ถือว่าเป็นเวอร์ชันใหม่
  if (ver.length() > 0 && ver != current_version) doUpdate();
#endif
}

// ===== MQTT Callback =====
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String msg = "";
  for (unsigned int i = 0; i < length; i++) msg += (char)payload[i];
  if (msg.indexOf("OTA") >= 0) {
    // ตั้ง flag ไปรันใน loop() แทน ไม่เปิด TLS ซ้อนใน MQTT callback
    ota_requested = true;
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
    client.subscribe("v1/devices/me/rpc/request/+");
    String attr = "{\"firmware_version\":\"" + current_version + "\",\"device_type\":\"" + String(device_type) + "\"}";
    client.publish("v1/devices/me/attributes", attr.c_str());
  } else {
    Serial.println(" ❌ failed rc=" + String(client.state()));
  }
}

// ===== Read Sensors (ทั้งสองบ่ออ่านทั้ง pH และ DO) =====
void readSensors() {
  ph_valid = do_valid = false; // กันค่ารอบเก่าถูกส่งซ้ำเมื่ออ่านไม่สำเร็จ

#ifdef SIMULATE_SENSORS
  // บอร์ดสำรองที่ไม่มีเซนเซอร์: ค่าจำลอง ใช้เฉพาะ env test
  phValue = 7.0f + random(-50, 51) / 100.0f;
  doValue = 5.0f + random(-100, 101) / 100.0f;
  ph_valid = do_valid = true;
  Serial.printf("🧪 SIMULATED pH: %.2f DO: %.2f\n", phValue, doValue);
  return;
#endif

  // เลือกค่า calibration ตามบ่อ
  float m = (strcmp(device_type, "post") == 0) ? post_m : pre_m;
  float c = (strcmp(device_type, "post") == 0) ? post_c : pre_c;

  // อ่าน pH
  if (!ph_ready) ph_ready = sensor_ph.begin();
  if (ph_ready && sensor_ph.measure()) {
    float raw  = constrain(sensor_ph.current(), 4.0, 20.0);
    float corr = raw + calculateError(raw, m, c);
    phValue    = ((corr - 4.0) / 16.0) * 14.0;
    ph_valid   = true;
    Serial.printf("pH: %.2f (I=%.3f mA)\n", phValue, corr);
  } else {
    ph_ready = false; // รีเซ็ตให้เรียก begin() ใหม่รอบหน้ากรณีเซนเซอร์ไฟตก
    Serial.println("❌ pH read error");
  }

  // อ่าน DO
  if (!do_ready) do_ready = sensor_do.begin();
  if (do_ready && sensor_do.measure()) {
    float raw  = constrain(sensor_do.current(), 4.0, 20.0);
    float corr = raw + calculateError(raw, m, c);
    doValue    = ((corr - 4.0) / 16.0) * 20.0;
    do_valid   = true;
    Serial.printf("DO: %.2f mg/L (I=%.3f mA)\n", doValue, corr);
  } else {
    do_ready = false; // รีเซ็ตให้เรียก begin() ใหม่รอบหน้ากรณีเซนเซอร์ไฟตก
    Serial.println("❌ DO read error");
  }
}

// ===== Supabase =====
// คืน true เมื่อไม่ต้องลองส่งรอบนี้อีก (สำเร็จ หรือถูกปฏิเสธแบบที่ส่งซ้ำก็ไม่ผ่าน)
bool sendToSupabase(time_t slot) {
  StaticJsonDocument<256> doc;
  doc["ts"]          = (uint64_t)slot * 1000ULL;
  doc["device_type"] = device_type;
  // ค่า calibration ดันค่าเกินช่วงได้เล็กน้อยที่ 20 mA ซึ่งฝั่งรับจะปฏิเสธ
  if (ph_valid) doc["ph"] = constrain(phValue, 0.0f, 14.0f);
  if (do_valid) doc["do"] = constrain(doValue, 0.0f, 20.0f);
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
  return code >= 200 && code < 500 && code != 408 && code != 429;
}

// ===== Setup =====
void setup() {
  Serial.begin(115200);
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
  if (!wm.autoConnect(apName.c_str())) { delay(3000); ESP.restart(); }

  // ปิด Modem Sleep ลดปัญหาเราเตอร์เตะเมื่อเปิดใช้งานต่อเนื่องระยะยาว
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);

  // บันทึกค่าถ้าเปลี่ยน แล้ว restart
  String new_token = String(custom_token.getValue());
  String new_type  = String(custom_type.getValue()); new_type.trim(); new_type.toLowerCase();
  if (new_token != saved_token || new_type != saved_type) {
    preferences.putString("token", new_token);
    preferences.putString("device_type", new_type);
    delay(1000); ESP.restart();
  }

  // สร้าง URL OTA ตาม device_type
  version_url = "https://raw.githubusercontent.com/kittikhun002/wastewater/main/" + String(device_type) + "_version.txt";
  update_url  = "https://github.com/kittikhun002/wastewater/releases/latest/download/" + String(device_type) + "_firmware.bin";

  Serial.println("\n===========================");
  Serial.println("🚀 Wastewater V" + current_version);
  Serial.println("📍 บ่อ: " + String(device_type));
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
  client.setKeepAlive(60); // การส่ง HTTPS อาจบล็อก loop ได้หลายวินาที
  client.setCallback(mqttCallback);

  // เช็ก OTA ตอนเปิดเครื่อง
  if (WiFi.status() == WL_CONNECTED) checkAndUpdate();

  // เปิด Hardware Watchdog หลังผ่าน WiFiManager/NTP/OTA ตอนบูตแล้ว
#if ESP_IDF_VERSION_MAJOR >= 5
  esp_task_wdt_config_t wdt_config = {
    .timeout_ms = WDT_TIMEOUT_SECONDS * 1000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
  if (esp_task_wdt_reconfigure(&wdt_config) == ESP_ERR_INVALID_STATE) {
    esp_task_wdt_init(&wdt_config);
  }
#else
  esp_task_wdt_init(&wdt_config);
#endif
  esp_task_wdt_add(NULL);
#else
  esp_task_wdt_init(WDT_TIMEOUT_SECONDS, true);
  esp_task_wdt_add(NULL);
#endif
  wdt_enabled = true;
}

// ===== Loop =====
void loop() {
  esp_task_wdt_reset();

  // รันคำสั่ง OTA ที่ได้รับจาก RPC นอก mqttCallback
  if (ota_requested) {
    ota_requested = false;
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

  // จัดการการเชื่อมต่อ MQTT
  if (!client.connected()) {
    reconnect();
  }
  if (!client.connected()) {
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
    if (offlineDuration > OFFLINE_RESTART_MS) {
      Serial.println("🔄 ออฟไลน์ต่อเนื่องเกิน 20 นาที! กำลังรีสตาร์ทบอร์ด...");
      delay(500);
      ESP.restart();
    }
  } else {
    client.loop();
    tbOfflineStartTime = millis(); // ถ้ายืนยันว่ายังเชื่อมต่ออยู่ ให้รีเซ็ตเวลาทิ้งไปเรื่อยๆ
    otaCheckedWhileOffline = false;
  }

  // หลังไฟดับถ้า WiFi มาแล้วแต่ NTP ยังไม่ซิงค์ ให้เร่งขอเวลาใหม่ทุก 60 วินาที
  static unsigned long lastNtpRetry = 0;
  if (!isTimeSynchronized() && WiFi.status() == WL_CONNECTED && millis() - lastNtpRetry > 60000) {
    lastNtpRetry = millis();
    configTime(0, 0, ntp_server_1, ntp_server_2);
  }

  // Measure once per UTC-aligned 10-minute slot. Both boards therefore use
  // exactly the same client-supplied ThingsBoard timestamp for each period.
  static time_t lastMeasuredSlot = 0;
  static time_t lastSentSlot = 0;
  static unsigned long lastPublishTry = 0;
  if (isTimeSynchronized()) {
    time_t slot = alignedTelemetrySlot();

    if (slot > lastMeasuredSlot) {
      lastMeasuredSlot = slot;
      readSensors();
    }

    if (slot > lastSentSlot && slot == lastMeasuredSlot && client.connected() &&
        millis() - lastPublishTry >= 5000) {
      lastPublishTry = millis();
      StaticJsonDocument<384> doc;
      doc["ts"] = (uint64_t)slot * 1000ULL;
      JsonObject values = doc.createNestedObject("values");
      values["version"]     = current_version;
      values["device_type"] = device_type;

      // ใช้ Key มาตรฐาน "ph" และ "do" ตรงๆ เลย
      if (ph_valid) values["ph"] = phValue;
      if (do_valid) values["do"] = doValue;

      char payload[384];
      serializeJson(doc, payload, sizeof(payload));
      if (client.publish("v1/devices/me/telemetry", payload)) {
        lastSentSlot = slot;
        Serial.println("📤 Sent: " + String(payload));
      } else {
        Serial.println("❌ Telemetry publish failed; will retry this slot");
      }
    }
  }

  // ส่ง Supabase แยกจาก ThingsBoard: ทางหนึ่งล่มอีกทางยังส่งได้ ลองใหม่ทุก 60 วินาทีภายใน slot
  static time_t lastSupabaseSlot = 0;
  static time_t lastSupabaseTrySlot = 0;
  static unsigned long lastSupabaseTry = 0;
  if (lastMeasuredSlot > lastSupabaseSlot && alignedTelemetrySlot() == lastMeasuredSlot &&
      (ph_valid || do_valid) && WiFi.status() == WL_CONNECTED && strlen(tb_token) >= 5 &&
      (lastSupabaseTrySlot != lastMeasuredSlot || millis() - lastSupabaseTry > 60000)) {
    lastSupabaseTrySlot = lastMeasuredSlot;
    if (sendToSupabase(lastMeasuredSlot)) lastSupabaseSlot = lastMeasuredSlot;
    lastSupabaseTry = millis();
  }

  // เช็ก OTA ปกติทุก 24 ชม. (ทำงานอิสระ ไม่สนว่า ThingsBoard จะหลุดหรือไม่)
  static unsigned long lastOtaCheck = 0;
  if (millis() - lastOtaCheck > 86400000) {
    lastOtaCheck = millis();
    checkAndUpdate();
  }

  // รีสตาร์ทล้าง RAM ทุก 7 วัน (หลังส่งทั้ง TB + Supabase เสร็จ) หรือเมื่อ Heap แตกเหลือน้อยเกินไป (ไม่ต้องรอ Supabase เพราะ TLS อาจล้มเหลวจาก Heap ไม่พอ)
  bool tbSentCurrentSlot = lastMeasuredSlot > 0 && lastSentSlot == lastMeasuredSlot;
  bool supabaseDoneOrSkipped = lastSupabaseSlot == lastMeasuredSlot || !(ph_valid || do_valid) ||
                               millis() >= SCHEDULED_RESTART_MS + 600000UL;
  bool scheduledDue = tbSentCurrentSlot && supabaseDoneOrSkipped && millis() >= SCHEDULED_RESTART_MS;
  bool lowHeapDue   = tbSentCurrentSlot && millis() > 300000UL && ESP.getMaxAllocHeap() < MIN_CONTIGUOUS_HEAP;
  if (scheduledDue || lowHeapDue) {
    Serial.printf("🧹 %s restart (uptime=%lu s, maxAlloc=%u)\n",
                  lowHeapDue ? "Low-heap" : "Scheduled",
                  millis() / 1000UL, (unsigned)ESP.getMaxAllocHeap());
    client.disconnect();
    delay(500);
    ESP.restart();
  }

  delay(10);
}