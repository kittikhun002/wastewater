# สรุปโปรเจกต์: ระบบเฝ้าระวังคุณภาพน้ำ บ่อบำบัดน้ำเสีย รพ.พระนั่งเกล้า

> สรุปจากการคุยกับ Claude Code (อัปเดต 26 พ.ย. 2569) ใช้แนบเข้าแอป Claude เพื่อคุยต่อได้ทันที
> อ้างอิงเอกสาร: Proposal_2-2568_A03.pdf (ขอบเขต 1.3, การออกแบบ 3.2–3.4, ER diagram 3.4.5, Data dictionary 3.4.6)

## 1. สถานะปัจจุบัน

### ฮาร์ดแวร์และ Firmware (repo `kittikhun002/wastewater`)
- easySense pH / O2 ต่อเข้า Mettler Toledo M200 ซึ่งส่งสัญญาณ 4–20 mA ออกไปยัง IOXESP32 4-20mA shield (I2C `0x44` = pH, `0x45` = DO) แล้วเข้าบอร์ด IOXESP32+
- ตั้ง WiFi, ThingsBoard token และชนิดบ่อ (`pre`/`post`) ผ่าน WiFiManager โดยบอร์ดเปิด AP ชื่อ `Wastewater-XXXX`
- วัดค่าทุก 10 นาที โดย sync เวลา NTP (UTC) ให้ทั้งสองบ่อมี timestamp ตรงกัน แล้วส่ง MQTT ไปที่ `thingsboard.lesyslab.com:1883` ด้วย key `ph`, `do`, `version`, `device_type`
- บอร์ดไม่เก็บข้อมูลไว้ในตัว ถ้าออฟไลน์ข้อมูลช่วงนั้นจะหายไป

### การอัปเดต OTA ผ่าน Git
1. แก้ `current_version` ใน `src/main.cpp` แล้ว commit และ push
2. `git tag vX.Y.Z && git push origin vX.Y.Z` ซึ่งจะสั่ง GitHub Actions ให้ build และสร้าง Release (`pre_firmware.bin`, `post_firmware.bin`)
3. **รอให้ Action build เสร็จก่อน**
4. แก้ `pre_version.txt` / `post_version.txt` ให้เป็นเวอร์ชันใหม่

บอร์ดเช็กอัปเดตตอนบูต, ทุก 24 ชม., เมื่อได้ RPC "OTA" และเมื่อ ThingsBoard หลุดเกิน 10 นาที ถ้าค่าในไฟล์ txt ไม่เท่ากับเวอร์ชันในบอร์ด บอร์ดจะโหลด release ล่าสุดมาแฟลช

### ThingsBoard
- เป็น ThingsBoard Professional อยู่บน server ที่อาจารย์เช่าไว้ เข้า SSH ได้
- Device: `Water station Before` (pre) สถานะ Active, `Water station After` (post) สถานะ **Inactive**
- ข้อมูล telemetry ถูกบันทึกลง DB บน server ผ่าน Root Rule Chain ที่ node Save Timeseries

## 2. ปัญหาที่พบ

| ปัญหา | รายละเอียด | วิธีแก้ |
|---|---|---|
| บ่อ After ออฟไลน์ | หลุดตั้งแต่ 14 พ.ย. 15:22 และไม่ connect กลับมาเลย (`lastConnectTime` ค้างที่ 12:51) | ไปดูที่บ่อ: ถ้ามี WiFi ชื่อ `Wastewater-XXXX` แปลว่าบอร์ดค้างอยู่ในโหมดตั้งค่า ถ้าไม่มี ให้เช็กไฟเลี้ยง/WiFi แล้วลองรีเซ็ตบอร์ด |
| AP portal ไม่มี timeout | ไฟกระพริบแล้วเราเตอร์ยังไม่พร้อม บอร์ดจะค้างอยู่ในหน้าตั้งค่าตลอด | เพิ่ม `wm.setConfigPortalTimeout(180)` และเพิ่ม watchdog |
| อาจวน OTA (pre) | `pre_version.txt` = 1.7.0 แต่โค้ดเป็น 1.7.2 | เช็ก attribute `firmware_version` ใน ThingsBoard แล้วแก้ไฟล์ txt ให้ตรง |
| เน็ตล่มก็สั่งอัปเดต | ถ้าอ่านไฟล์ version ไม่ได้จะได้ค่า `""` ซึ่งถูกนับว่าไม่ตรง | ข้ามการอัปเดตเมื่อได้ค่าว่าง |
| Release "latest" | มี tag v5.0.0 (`current_version = "5.0"`) | เช็กหน้า Releases บน GitHub ว่าตัวไหนติดป้าย Latest |
| ข้อมูลช่วงออฟไลน์หาย | ไม่มีการเก็บข้อมูลไว้ส่งทีหลัง | (ทางเลือก) เก็บค่าลง flash แล้วส่งย้อนหลังด้วย `ts` เดิม |
| ไม่ตรงกับ proposal | proposal ระบุว่าสถานีก่อนบำบัดวัดแค่ pH แต่โค้ดอ่าน DO ทั้งสองบ่อ | ยืนยันฮาร์ดแวร์จริงที่หน้างาน |

## 3. แผนเว็บแอปพลิเคชัน (ตาม proposal)

### การตัดสินใจ
- **รันบน server เดียวกับ ThingsBoard** (เครื่องที่อาจารย์เช่า มี SSH) ถ้าสเปกเครื่องพอ
- **ESP32 ไม่ต้องแก้โค้ด** ให้ ThingsBoard ส่งต่อข้อมูลให้ Back-End แทน
- Back-End มี DB ของตัวเองตาม ER diagram ในบทที่ 3.4.5 และใช้ ThingsBoard ทำหน้าที่รับข้อมูลจากอุปกรณ์เท่านั้น

### สถาปัตยกรรม
```
ESP32 ──MQTT──▶ ThingsBoard (เหมือนเดิม)
                     │ Rule Chain: REST API Call
                     ▼
              Back-End (Node.js/Express) ──▶ DB ของระบบ (ตาราง 3.3–3.14)
                │        └──▶ LINE Messaging API (แจ้งเตือน + webhook)
                ▼
         React Web App ── https://wastewater.lesyslab.com (nginx + Let's Encrypt)
```

### ขั้นตอน
1. ~~ตรวจสเปก server~~ ทำแล้ว ผ่านเกณฑ์ (ดูผลตรวจด้านล่าง)
2. ขออนุญาตอาจารย์ และขอ subdomain (เช่น `wastewater.lesyslab.com`)
3. ตั้ง DB และ Back-End ตาม data dictionary
4. Script ย้ายข้อมูลเก่าจาก ThingsBoard REST API (`/api/plugins/telemetry/DEVICE/{id}/values/timeseries`) ไปตาราง `measurement_data`
5. เพิ่ม node REST API Call ใน Root Rule Chain ให้ส่งค่าใหม่เข้า Back-End
6. ทำหน้าเว็บ 7 หน้า: Login, Dashboard, History (รายวัน/รายเดือน + Export CSV), Manual Entry, Device Manager, User Management, System Log
7. ทำ LINE OA: แจ้งเตือนเมื่อค่าเกินเกณฑ์, Rich menu, ผูกบัญชี

### ผลตรวจ server (26 พ.ย. 2569, อ่านค่าอย่างเดียว)
**สรุป: สเปกผ่านเกณฑ์ ใช้เครื่องเดียวกับ ThingsBoard ได้**

| ส่วน | รายละเอียด |
|---|---|
| เครื่อง | VPS `vmi3235355`, IP `217.216.111.199`, Ubuntu 24.04.4 LTS, x86_64, timezone CET |
| CPU | 4 vCPU AMD EPYC (KVM) ThingsBoard ใช้เฉลี่ยประมาณครึ่งคอร์ |
| RAM | 7.8 GB, ว่างประมาณ 3.2 GB (VS Code Remote + Copilot กินไปอีกราว 1.3 GB ขณะต่ออยู่) |
| Swap | **ไม่มี (0 B)** |
| Disk | 72 GB ใช้ไป 9.9 GB (14%) |
| ThingsBoard | PE 4.3.1 ติดตั้งแบบ `.deb` (ไม่ใช้ Docker), service `thingsboard`, Java heap `-Xms2G -Xmx2G`, ใช้ RAM 2.8 GB, config อยู่ที่ `/usr/share/thingsboard/conf/thingsboard.conf` |
| DB | PostgreSQL 16 (`localhost:5432`, ฐานข้อมูล `thingsboard`), telemetry เก็บใน SQL (`DATABASE_TS_TYPE=sql`) แบ่ง partition รายเดือน |
| พอร์ตที่เปิดสู่ภายนอก | 22 SSH, 1883 MQTT, 8080 หน้าเว็บ ThingsBoard (HTTP), 7070, 9090 |
| nginx / Docker | ยังไม่มีทั้งคู่ |
| OOM | **ยังไม่ทราบ** user `thingsboard` ไม่มีสิทธิ์อ่าน log ของระบบ ต้องใช้ `sudo journalctl -k` (service `thingsboard` เริ่มรันใหม่ 19 พ.ย. 06:51 CET ยังไม่รู้สาเหตุ) |
| ไฟล์อื่น | `~/thingsboard_backup.sql` (backup DB) |

**ก่อนเริ่มทำเว็บ (ต้องขออนุญาตอาจารย์):**
1. เพิ่ม swap 2–4 GB เพื่อกันไม่ให้ OOM killer ปิด ThingsBoard
2. ติดตั้ง nginx + Let's Encrypt (HTTPS) เป็น reverse proxy ให้เว็บใหม่ และจะทำให้ ThingsBoard ด้วยก็ได้
3. ไม่ build เว็บบน server (`npm run build` กิน RAM) ให้ build บนเครื่องตัวเองหรือ GitHub Actions แล้วส่งไฟล์ขึ้นไป
4. DB ของเว็บแยกเป็นฐานข้อมูลใหม่ใน PostgreSQL ตัวเดิม ดึงข้อมูลเก่าผ่าน REST API ของ ThingsBoard หรือขอ user PostgreSQL แบบอ่านอย่างเดียว
5. เข้า server ด้วย SSH key (`ssh thingsboard@217.216.111.199`) แทนการต่อผ่าน VS Code Remote เพื่อประหยัด RAM ฝั่ง server

### สิทธิ์ผู้ใช้ (ตาม proposal 1.3.6)
- **User**: สมัครแล้วรอ Admin อนุมัติ, ดู Dashboard/History ของโรงพยาบาลตัวเอง, Export CSV, บันทึกค่าแมนนวล, ผูก LINE, ตั้งค่าแจ้งเตือน
- **Admin** (อาจารย์/ผู้ดูแลระบบ): ทุกอย่างที่ User ทำได้ บวกจัดการอุปกรณ์, จัดการผู้ใช้ และดู System Log
- ผู้ใช้ประเภท "ผู้ดู" ให้ใช้ role User

## 4. สิ่งที่ยังค้างอยู่
- [ ] ไปดูบอร์ดบ่อ After ที่หน้างาน
- [ ] เช็ก `firmware_version` ของทั้งสองบอร์ดใน ThingsBoard
- [x] ตรวจสเปก server (26 พ.ย. 2569): ใช้เครื่องเดียวกับ ThingsBoard
- [ ] เปลี่ยนรหัสผ่าน SSH ของ user `thingsboard`
- [ ] ขออนุญาตอาจารย์: เพิ่ม swap, ติดตั้ง nginx + HTTPS, ขอ subdomain
- [ ] แก้ firmware: portal timeout, watchdog, ข้ามการอัปเดตเมื่อได้ version ว่าง
- [ ] เริ่มโปรเจกต์ Back-End + Web
