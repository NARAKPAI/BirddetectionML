# SmartBirdRepellent - Bird Detection System

ระบบตรวจจับนกพิราบและขับไล่นกอัตโนมัติ โดยแบ่งการทำงานแบบ Edge Offloading:
- **PC Host (กล้อง & เซิร์ฟเวอร์):** ดึงภาพจาก Webcam, ย่อขนาดภาพเป็น 224x224 (RGB565) และส่งผ่าน Serial UART ไปยังบอร์ด ESP32-S3 พร้อมแสดงผลผ่าน Web Dashboard หรือหน้าต่าง GUI
- **ESP32-S3 / Node 2 (Dual-Core Edge AI + Sensor Gateway + Turret Control):**
  - **Core 1:** ประมวลผลโมเดล Deep Learning (`ESPDetDetect`), คำนวณพิกัด 3D Parallax ชดเชยตำแหน่งเว็บแคม–Servo, ควบคุม **Servo 2 แกน (Pan/Tilt)** และ **Laser** แบบ Closed-loop (`STANDBY -> SWEEPING 5s -> RECHECK -> SAFETY_BLOCK`) พร้อมส่งพิกัดและ Telemetry กลับ PC
  - **Core 0:** อ่านค่าระยะทางจาก **VL53L0X** (`SDA=4`, `SCL=5`), อ่านแรงดัน/กระแสไฟเลี้ยง Servo จาก **INA219** (`SDA=8`, `SCL=9`), รับค่าสภาพแวดล้อมจาก **Node 1** ผ่าน **ESP-NOW**, ประเมิน **Fail-Fast Pipeline** และอัปเดตสถานะรวมค่า INA219 ขึ้น **Firebase Realtime Database** (`/live_status/Node_02`)
- **ESP32 / Node 1 (Environment Sensor Node):**
  - อ่านค่า **PIR** (`GPIO 27`), **LDR** (`GPIO 32`), และ **DHT11** (`GPIO 18`) แล้วส่งข้อมูลไปยัง Node 2 ผ่าน **ESP-NOW** และขึ้น Firebase (`/live_status/Node_01`) ทุกๆ 2 วินาที

---

## สารบัญ
1. [ข้อกำหนดเบื้องต้น (Prerequisites)](#1-ข้อกำหนดเบื้องต้น-prerequisites)
2. [การติดตั้ง Dependencies](#2-การติดตั้ง-dependencies)
3. [การเตรียมบอร์ด ESP32-S3 (Node 2), Node 1 และแฟลชเฟิร์มแวร์](#3-การเตรียมบอร์ด-esp32-s3-node-2-node-1-และแฟลชเฟิร์มแวร์)
4. [Fail-Fast Pipeline (การตัดสินใจทำงาน)](#4-fail-fast-pipeline-การตัดสินใจทำงาน)
5. [วิธีรัน PC Host](#5-วิธีรัน-pc-host)
   - [แบบที่ 1: Web Stream Server (แนะนำ)](#แบบที่-1-web-stream-server-แนะนำ)
   - [แบบที่ 2: Desktop GUI Window](#แบบที่-2-desktop-gui-window)
6. [พารามิเตอร์และตัวเลือก (CLI Options)](#6-พารามิเตอร์และตัวเลือก-cli-options)
7. [การรีโมตดูผลผ่าน Internet (Cloudflare Tunnel)](#7-การรีโมตดูผลผ่าน-internet-cloudflare-tunnel)
8. [การแก้ไขปัญหาเบื้องต้น (Troubleshooting)](#8-การแก้ไขปัญหาเบื้องต้น-troubleshooting)

---

## 1. ข้อกำหนดเบื้องต้น (Prerequisites)

- **Python:** เวอร์ชัน 3.10 ขึ้นไป
- **Hardware:**
  - บอร์ด **ESP32-S3** ที่แฟลชเฟิร์มแวร์ `pigeon_detect` เรียบร้อยแล้ว เชื่อมต่อผ่านสาย USB
  - กล้อง **USB Webcam** หรือกล้องโน้ตบุ๊ก

---

## 2. การติดตั้ง Dependencies

เปิด Terminal / PowerShell ในโฟลเดอร์โปรเจกต์ `BirddetectionML`:

### บน Windows:
```powershell
# 1. สร้าง Virtual Environment (ถ้ายังไม่มี)
python -m venv venv

# 2. เปิดใช้งาน Virtual Environment
.\venv\Scripts\activate

# 3. ติดตั้งไลบรารีที่จำเป็น
pip install -r requirements.txt
```

### บน macOS / Linux:
```bash
# 1. สร้าง Virtual Environment
python3 -m venv venv

# 2. เปิดใช้งาน Virtual Environment
source venv/bin/activate

# 3. ติดตั้งไลบรารีที่จำเป็น
pip install -r requirements.txt
```

> **ไลบรารีหลักที่ใช้งาน:** `opencv-python`, `numpy`, `pyserial`, `fastapi`, `uvicorn`

---

## 3. การเตรียมบอร์ด ESP32-S3 (Node 2), Node 1 และแฟลชเฟิร์มแวร์

1. **ตั้งค่า Wi-Fi และ Firebase (สำหรับ Node 2 / Core 0):**
   - คัดลอกไฟล์ [examples/pigeon_detect/main/gateway/secrets.h.example](file:///C:/Build/cedt/embeded_project/BirddetectionML/examples/pigeon_detect/main/gateway/secrets.h.example) เป็น `examples/pigeon_detect/main/gateway/secrets.h`
   - กรอก `WIFI_SSID`, `WIFI_PASSWORD` และ `FIREBASE_DATABASE_URL` ให้เรียบร้อย *(ต้องใช้ Wi-Fi SSID เดียวกันกับ Node 1 เพื่อให้ ESP-NOW อยู่บน Channel เดียวกัน)*
2. **ต่อวงจรฮาร์ดแวร์บน Node 2 (ESP32-S3):**
   | อุปกรณ์ | Interface | ขา GPIO | หมายเหตุ |
   | :--- | :--- | :--- | :--- |
   | **VL53L0X** | `I2C_NUM_0` (`0x29`) | `SDA = 4`, `SCL = 5` | วัดระยะทางปลอดภัย (`>= 30 cm`) และชดเชย Parallax |
   | **INA219** | `I2C_NUM_1` (`0x40`) | `SDA = 8`, `SCL = 9` | วัดแรงดัน (`V`), กระแส (`mA`), กำลังไฟ (`mW`) ของราง 5V Servo |
   | **Servo Pan** | `LEDC PWM` (50Hz, 14-bit) | `GPIO 10` | หมุนซ้าย-ขวา (`15°–165°`, Home `90°`) |
   | **Servo Tilt** | `LEDC PWM` (50Hz, 14-bit) | `GPIO 11` | ก้ม-เงย (`0°–90°` กดลงพื้นปลอดภัย, Home `0°`) |
   | **Laser (KY-008)** | `GPIO Output` | `GPIO 14` | เปิดเฉพาะตอนพบนก + ผ่าน Safety Interlock |
   - **หมายเหตุ:** แยกแหล่งจ่ายไฟ `5V` (อย่างน้อย 2A) สำหรับ Servo ผ่าน INA219 และต่อ **GND ร่วมกับ ESP32-S3** และเสียบสาย USB-C ที่ช่อง **`UART`** ของบอร์ดสำหรับรับภาพจาก PC Host
3. **Build, Flash และดู MAC Address ของ Node 2 (ผ่าน ESP-IDF Terminal):**
   ```powershell
   cd examples/pigeon_detect
   idf.py set-target esp32s3
   idf.py -p COM5 build flash monitor
   ```
   - ในหน้าจอ Monitor ช่วงบูต (`115200` baud) ให้จดค่า **`NODE2_MAC:XX:XX:XX:XX:XX:XX`** เอาไว้
   - กด `Ctrl + ]` เพื่อออกจาก Monitor ก่อนรัน PC Host
4. **ตั้งค่าและอัปโหลดโค้ดให้ Node 1 (ESP32 Arduino):**
   - นำค่า `NODE2_MAC` ที่ได้ไปใส่ในตัวแปร `node2MacAddress[]` ของโค้ด Node 1 (`.ino`)
   - ตรวจสอบว่า `WIFI_SSID` และ `WIFI_PASSWORD` ใน `secrets.h` ของ Node 1 ตรงกับ Node 2 แล้ว Upload ผ่าน Arduino IDE (ดู Monitor ของ Node 1 ที่ Baud **`115200`**)
5. **การดูผล `STATUS:...` บน Serial Monitor ของ Node 2:**
   - หลังบูต self-test เสร็จ Node 2 จะสลับ `UART0` ไปที่ **`2000000` baud (2 Mbps)** เพื่อรับภาพจาก PC
   - หากต้องการดูผล `STATUS:{"should_work":...,"reason":"..."}` โดยตรง ให้ปิด `stream_pc.py` / `stream_server.py` ก่อน แล้วรัน:
     ```powershell
     idf.py -p COM5 monitor -b 2000000
     ```
6. **ตรวจสอบพอร์ต Serial (COM Port / Device Port):**
   - **Windows (PowerShell):**
     ```powershell
     [System.IO.Ports.SerialPort]::GetPortNames()
     ```
     หรือกด `Win + X` -> **Device Manager** -> **Ports (COM & LPT)** (เช่น `COM5`, `COM8`)
   - **macOS / Linux:** `ls /dev/cu.usb*` หรือ `ls /dev/ttyUSB*`

---

## 4. Fail-Fast Pipeline (การตัดสินใจทำงาน)

ทุกๆ 2 วินาที Core 0 ของ Node 2 จะตรวจสอบเงื่อนไขเรียงจากข้อ 1 -> 6 หากไม่ผ่านข้อใดจะหยุดทันทีและส่งค่า `should_work: false` พร้อมเหตุผล:

| ลำดับ | เงื่อนไข | แหล่งข้อมูล | เกณฑ์ที่ผ่าน (PASS) | เหตุผลเมื่อไม่ผ่าน (`reason`) |
| :--- | :--- | :--- | :--- | :--- |
| 1 | สถานะการเชื่อมต่อ Node 1 | ESP-NOW (`last_rx_us`) | อัปเดตล่าสุดไม่เกิน `10` วินาที | `NODE_OFFLINE` |
| 2 | ช่วงเวลา (กลางวัน/กลางคืน) | `ldr_percent` (Node 1) | `>= 30.0 %` | `NIGHT_TIME` |
| 3 | การตรวจจับการเคลื่อนไหว | `pir` (Node 1) | `== 1` | `NO_MOTION` |
| 4 | การยืนยันเป้าหมายด้วย AI | `bird_detected` & `confidence` (Core 1) | `true` และ `>= 70.0 %` | `NO_BIRD` |
| 5 | ระยะปลอดภัยด้านหน้า | `distance_cm` (VL53L0X) | `>= 30.0 cm` หรือ `-1` (พ้นระยะ) | `UNSAFE_DISTANCE` |
| 6 | อุณหภูมิการทำงาน | `temp` (Node 1) | `< 45.0 °C` | `OVERHEAT` |

เมื่อผ่านครบทั้ง 6 ข้อ ระบบจะส่งออกทาง Serial Monitor เป็น:
```text
STATUS:{"should_work":true,"reason":"READY_TO_ACTIVATE"}
```

### Closed-Loop Deterrence & Safety Interlock (Core 1)
- **`STANDBY`:** ปิด Laser และ Detach PWM (`duty = 0`) เพื่อลดความร้อนและกินไฟของ Servo
- **`SWEEPING` (~5 วินาที):** เมื่อพบนกและผ่าน Safety Check (ระยะ `>= 30 cm`, ไฟ INA219 `>= 4.2V` และ `<= 1800 mA`, มุม Tilt ในช่วง `0°–90°`) จะเปิด Laser และกวาด Servo รอบเป้า (`±8°`) เป็นเวลา 5 วินาที
- **`RECHECK`:** ปิด Laser เพื่อตรวจซ้ำด้วย ML หากนกยังอยู่จะวนไล่ซ้ำ หากไม่อยู่แล้วจะกลับท่า Home (`Pan=90°, Tilt=0°`) และ Detach Servo
- **`SAFETY_BLOCK`:** หากไม่ผ่านเงื่อนไขความปลอดภัยหรือไฟเลี้ยงผิดปกติ จะตัด Laser และ Detach Servo ทันที

### ข้อมูลที่ส่งขึ้น Firebase RTDB (`/live_status/Node_02`)
Core 0 จะส่งสถานะล่าสุดพร้อมค่า **INA219** ขึ้น Firebase ทุก 2 วินาที:
```json
{
  "uptime_sec": 120,
  "sensors": {
    "distance_cm": 120.5,
    "ina219": {
      "bus_voltage_v": 5.02,
      "current_ma": 145.3,
      "power_mw": 729.4
    }
  },
  "decision": {
    "should_work": false,
    "is_safe": true,
    "safety_status": "SAFE",
    "reason": "NO_BIRD"
  },
  "turret": {
    "state": "STANDBY",
    "pan_deg": 90.0,
    "tilt_deg": 0.0,
    "laser_on": false
  }
}
```

---

## 5. วิธีรัน PC Host

เข้าไปที่โฟลเดอร์ `pc_host` หรือรันจากรูทโปรเจกต์:

### แบบที่ 1: Web Stream Server (แนะนำ)
สคริปต์ [pc_host/stream_server.py](file:///C:/Build/cedt/embeded_project/BirddetectionML/pc_host/stream_server.py) จะเปิด Web Dashboard ที่แสดงภาพสตรีมแบบเรียลไทม์ พร้อม Bounding Box, FPS, สถานะการเชื่อมต่อ และบันทึกประวัติการตรวจจับ

```powershell
# รันด้วยค่า default (พอร์ต COM8 บน Windows, กล้องตัวแรก index 0, Web Port 8000)
python pc_host/stream_server.py

# หรือระบุ COM Port และเลือกกล้องด้วยตนเอง
python pc_host/stream_server.py --port COM8 --camera 0 --http-port 8000
```

เมื่อเซิร์ฟเวอร์เริ่มทำงาน ให้เปิดเว็บบราวเซอร์ไปที่:
👉 **[http://localhost:8000](http://localhost:8000)**

#### Endpoint ต่างๆ ที่ให้บริการ:
- `/` : หน้า Web Dashboard (แสดงวิดีโอสด, FPS, สถานะ ESP32, ตาราง Event Log)
- `/video_feed` : MJPEG Video Stream สำหรับนำไปฝังในเว็บอื่น
- `/snapshot.jpg` : รูปภาพ JPEG ล่าสุด
- `/status` : ข้อมูลสถานะระบบในรูปแบบ JSON

---

### แบบที่ 2: Desktop GUI Window
สคริปต์ [pc_host/stream_pc.py](file:///C:/Build/cedt/embeded_project/BirddetectionML/pc_host/stream_pc.py) จะเปิดหน้าต่าง OpenCV บนหน้าจอคอมพิวเตอร์โดยตรง เหมาะสำหรับการทดสอบหน้าเครื่องอย่างรวดเร็ว

```powershell
# บน Windows (กำหนดพอร์ตผ่าน Environment Variable หากไม่ได้ใช้ COM8)
$env:SMARTBIRD_COM_PORT="COM8"
python pc_host/stream_pc.py

# บน macOS / Linux
export SMARTBIRD_COM_PORT="/dev/cu.usbmodem1101"
python pc_host/stream_pc.py
```
*💡 กดปุ่ม **`q`** บนหน้าต่างวิดีโอเพื่อปิดโปรแกรม*

---

## 6. พารามิเตอร์และตัวเลือก (CLI Options)

สคริปต์ `stream_server.py` รองรับอาร์กิวเมนต์คำสั่งดังต่อไปนี้:

| Argument | ค่าเริ่มต้น (Default) | คำอธิบาย |
| :--- | :--- | :--- |
| `--port` | Auto-detect (COM8 บน Win) | Serial Port ของ ESP32 (เช่น `COM8`, `/dev/ttyUSB0`) |
| `--baud` | `2000000` | Baud Rate ของ Serial UART (ต้องตรงกับ firmware) |
| `--camera` | `0` | Index ของกล้อง Webcam (0 = กล้องหลัก, 1 = กล้องเสริม) |
| `--host` | `0.0.0.0` | Bind IP Address สำหรับ Web Server |
| `--http-port` | `8000` | พอร์ตสำหรับเปิด Web Dashboard |
| `--stream-fps` | `15.0` | อัตราเฟรมเรตสูงสุดในการสตรีมภาพผ่านเว็บ |
| `--jpeg-quality` | `75` | คุณภาพของภาพ JPEG สตรีม (10 - 95) |

ตัวอย่างการรันแบบปรับแต่งเต็มรูปแบบ:
```powershell
python pc_host/stream_server.py --port COM5 --baud 2000000 --camera 1 --http-port 8080 --stream-fps 20
```

---

## 7. การรีโมตดูผลผ่าน Internet (Cloudflare Tunnel)

หากต้องการเปิดให้เครื่องอื่นภายนอกเครือข่ายเข้าดู Web Dashboard ได้ สามารถใช้ Cloudflare Tunnel ผ่านสคริปต์ `start_tunnel.sh`:

### บน Windows:
```powershell
powershell -ExecutionPolicy Bypass -File pc_host/start_tunnel.ps1 8000
```

### บน macOS / Linux:
```bash
bash pc_host/start_tunnel.sh 8000
```
ระบบจะสร้าง URL แบบชั่วคราว เช่น `https://xxxx.trycloudflare.com` สำหรับนำไปเปิดบนมือถือหรือเครือข่ายภายนอก

---

## 8. การแก้ไขปัญหาเบื้องต้น (Troubleshooting)

1. **`Cannot open webcam` / หน้าจอไม่ขึ้นภาพกล้อง:**
   - ตรวจสอบว่ามีโปรแกรมอื่นเปิดกล้องค้างไว้หรือไม่ (เช่น Zoom, Teams, Camera app)
   - ลองเปลี่ยน index กล้อง เช่น `--camera 1` หรือ `--camera 2`

2. **`Could not open port COM...` / Permission Error:**
   - ตรวจสอบว่าปิด Serial Monitor อื่นๆ เช่น ESP-IDF Monitor, Arduino IDE, PuTTY ก่อนรันสคริปต์
   - ถอดสาย USB เสียบใหม่ หรือตรวจดูหมายเลขพอร์ตใน Device Manager ให้ถูกต้อง

3. **ESP32 ไม่ตอบกลับ หรือขึ้นสถานะ Disconnected:**
   - ตรวจสอบค่า Baud rate (ต้องเป็น `2000000`)
   - กดปุ่ม `EN` / `RST` บนบอร์ด ESP32 เพื่อรีเซ็ตบอร์ดใหม่
   - ตรวจสอบว่าโปรเจกต์ในบอร์ด ESP32 แฟลชเฟิร์มแวร์ตรวจจับนกเรียบร้อยและกำลังรอรับภาพผ่าน UART
