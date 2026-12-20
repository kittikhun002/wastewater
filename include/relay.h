#pragma once
#include <Arduino.h>

// Relay 30A (T90-5VDC, jumper H) ที่ IO26 ต่อไฟ L ของระบบปั๊มผ่าน COM-NC
// LOW = ระบบเดินปกติ, HIGH = ตัดไฟระบบ
// Magnetic ที่ IO25 เป็น INPUT_PULLUP: หน้าสัมผัสปิด = 1 (LOW), เปิด = 0 (HIGH)
//
// Timer DH48S-2Z ที่ IO27 (INPUT_PULLUP) ต่อหน้าสัมผัส NC2(4) กับ COM2(1)=GND
// กลับลอจิกจากระดับ GPIO: 1 = หน้าสัมผัสปิด (LOW), 0 = หน้าสัมผัสเปิด (HIGH)

void relayBegin();          // เรียกเป็นอย่างแรกใน setup()
void relayStartTask();      // รับคำสั่ง cut / run / status ทาง Serial และเฝ้าดู timer (ใช้ได้แม้ WiFi ยังไม่ต่อ)
void relaySetCut(bool cut);  // จำสถานะลง NVS และไม่วัดค่าระหว่างตัดไฟ
bool relayIsCut();
int  timerLevel();          // สถานะกลับลอจิกหลัง debounce: ปิด = 1, เปิด = 0
int  magneticLevel();       // เหมือน timerLevel(): ปิด = 1, เปิด = 0

// ช่วงวัดของบ่อ pre (ปั๊มหยุดและ timer กำลังนับ): เปิดเมื่อ magnetic เปลี่ยนเป็น 0 และปิดเมื่อ timer หรือ magnetic เปลี่ยนเป็น 1
// เวลาที่ตั้งบน timer คือช่วง timer = 0 (ยืนยันจาก pump_events 2026-12-20: ตั้ง 28 นาที ได้ 28:00 พอดี) ครบเวลาแล้วจึงเป็น 1
// ลำดับจริง: magnetic 0 → (timer นับ = ช่วงวัด) → timer 1 → timer 0 + magnetic 1 (ปั๊มเดิน) → magnetic 0
// ตรวจใน relayTask ทุก 10 ms จึงไม่พลาดแม้ loop() จะบล็อกตอนส่ง HTTPS
// คืน true ถ้าช่วงเปิดอยู่ โดย seq เพิ่มทุกครั้งที่เปิดช่วงใหม่ และ openedMs คือ millis() ตอนเปิด
bool pumpWindow(uint32_t& seq, unsigned long& openedMs);

// บันทึกการเปลี่ยนสถานะ timer / magnetic / relay ไว้รอส่ง Supabase (ตาราง pump_events)
// เก็บใน RAM ถ้าเต็มจะทิ้งรายการเก่าสุด รายการแรกหลังบูตคือสถานะตอนบูต
struct PumpEvent {
  uint32_t seq;      // เพิ่มทีละ 1 ใช้บอกว่าส่งถึงรายการไหนแล้ว
  uint32_t ms;       // millis() ตอนเปลี่ยน
  int64_t  epochMs;  // 0 = ยังไม่รู้เวลาจริง (NTP ยังไม่ซิงค์)
  uint8_t  timer, magnetic;
  bool     cut;
};
// คัดลอกรายการเก่าสุดไม่เกิน max โดยไม่ลบ เรียกเมื่อ NTP ซิงค์แล้วเท่านั้น
// เวลาจริงถูกคำนวณครั้งเดียวแล้วจำไว้ การส่งซ้ำจึงได้เวลาเดิมและไม่เกิดแถวซ้ำ
size_t pumpEventsPeek(PumpEvent* out, size_t max, int64_t nowEpochMs);
void   pumpEventsDrop(uint32_t upToSeq); // ลบรายการที่ส่งแล้ว
size_t pumpEventsCount();

// ล้าง WiFi ที่จำไว้: กดปุ่ม BOOT (IO0) ค้าง 3 วินาทีหลังบอร์ดบูตแล้ว หรือพิมพ์ wifireset ทาง Serial
// บอร์ดจะรีสตาร์ทแล้ว setup() เรียก consumeWifiResetRequest() เพื่อเปิดหน้าตั้งค่าทันที
// (token และ device_type ยังอยู่ แก้ได้ในหน้าตั้งค่าเดียวกัน)
bool consumeWifiResetRequest();

// RPC จาก ThingsBoard: setRelay (params true = ตัดไฟ, false = ปกติ) และ getRelay
// คืน true เมื่อเป็นคำสั่งของ relay โดย reply คือ JSON ที่ต้องตอบกลับ
// allowed = false (เช่นบ่อ post ที่ไม่มี relay) จะปฏิเสธคำสั่ง
bool relayHandleRpc(const String& msg, bool allowed, String& reply);
