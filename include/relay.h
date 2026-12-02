#pragma once
#include <Arduino.h>

// Relay 30A (T90-5VDC, jumper H) ที่ IO26 ต่อไฟ L ของระบบปั๊มผ่าน COM-NC
// LOW = ระบบเดินปกติ, HIGH = ตัดไฟระบบ
//
// Timer DH48S-2Z ที่ IO27 (INPUT_PULLUP) ต่อหน้าสัมผัส NC2(4) กับ COM2(1)=GND
// 0 = หน้าสัมผัสปิด (timer ไม่มีไฟ หรือกำลังนับ), 1 = หน้าสัมผัสเปิด (นับครบ หรือสายขาด)

void relayBegin();          // เรียกเป็นอย่างแรกใน setup()
void relayStartTask();      // รับคำสั่ง cut / run / status ทาง Serial และเฝ้าดู timer (ใช้ได้แม้ WiFi ยังไม่ต่อ)
void relaySetCut(bool cut);
bool relayIsCut();
int  timerLevel();          // 0 หรือ 1 หลัง debounce

// RPC จาก ThingsBoard: setRelay (params true = ตัดไฟ, false = ปกติ) และ getRelay
// คืน true เมื่อเป็นคำสั่งของ relay โดย reply คือ JSON ที่ต้องตอบกลับ
// allowed = false (เช่นบ่อ post ที่ไม่มี relay) จะปฏิเสธคำสั่ง
bool relayHandleRpc(const String& msg, bool allowed, String& reply);
