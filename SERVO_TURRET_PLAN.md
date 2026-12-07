# แผนการพัฒนา: 2-Axis Servo + Laser Tracking (ชดเชย Parallax ด้วย VL53L1X v2 + INA219)

เอกสารนี้สรุปสถาปัตยกรรม, การต่อสาย, สูตรคำนวณพิกัด 3 มิติ และขั้นตอนการ Implement สำหรับต่อยอดจากระบบตรวจจับนกพิราบ (`ESPDetDetect`) ไปสู่การควบคุมป้อมปืน Servo 2 แกนและ Laser

---

## 1. ภาพรวมสถาปัตยกรรม (System Architecture)

1. **PC Host (`pc_host/stream_server.py`)**
   - ส่งภาพขนาด `224x224` (RGB565BE) ไปยัง ESP32-S3 ผ่าน Serial (`2,000,000 baud`)
   - รับผลลัพธ์ `RES:PIGEON,...` และ telemetry ของป้อมปืน `RES:TURRET,...` มาแสดงบนหน้าจอวิดีโอเพื่อช่วย Debug/Calibrate
2. **ESP32-S3 Core 0 (`examples/pigeon_detect/main/gateway/sensor_gateway.cpp`)**
   - อ่านระยะทาง `distance_cm` จาก **VL53L1X v2**
   - อ่านแรงดัน (`V`) และกระแส (`mA`) ของไฟเลี้ยง Servo จาก **INA219**
   - ประเมินเงื่อนไขความปลอดภัย `should_work` (เช่น ระยะต้อง >= 30 cm, ความมั่นใจ AI, สภาพแวดล้อม)
   - แชร์ค่า `distance_cm`, `should_work`, และ `servo_power` ไปยัง Core 1 แบบ thread-safe (ผ่าน `s_state_mux`)
3. **ESP32-S3 Core 1 (`examples/pigeon_detect/main/app_main.cpp` + `turret_control`)**
   - รัน ML Inference (`detect->run(img)`) ได้กรอบ `(x1, y1, x2, y2)` และ `score` ในพิกัด `0..224`
   - คำนวณมุม **Pan / Tilt** ด้วยสูตร 3D Parallax (ชดเชยตำแหน่งที่เว็บแคมกับหัว Servo วางไม่ตรงกัน)
   - สั่ง **Servo PWM (50 Hz)** และคุม **Laser** ตามเงื่อนไขความปลอดภัย

---

## 2. ตารางการเชื่อมต่อ Hardware (ESP32-S3)

ESP32-S3 มี Hardware I2C 2 ชุด (`I2C_NUM_0`, `I2C_NUM_1`) จึงแยกบัสระหว่าง VL53L1X v2 และ INA219 ได้โดยตรง:

| อุปกรณ์ | Interface | ขา GPIO | หมายเหตุ |
| :--- | :--- | :--- | :--- |
| **VL53L1X v2** | `I2C_NUM_0` (`0x29`) | `SDA = 4`, `SCL = 5` | วัดระยะ ~0–400 cm *(ต้องอัปเดตจากโค้ดเดิมที่เป็น VL53L0X ขา 20/21)* |
| **INA219** | `I2C_NUM_1` (`0x40`) | `SDA = 8`, `SCL = 9` | วัดแรงดัน (`V`) และกระแส (`mA`) ของรางไฟเลี้ยง Servo |
| **Servo Pan** | `LEDC PWM` (50 Hz) | `GPIO 15` | หมุนซ้าย-ขวา (pulse `500–2500 µs` สำหรับ `0°–180°`) |
| **Servo Tilt** | `LEDC PWM` (50 Hz) | `GPIO 16` | ก้ม-เงย (pulse `500–2500 µs` สำหรับ `0°–180°`) |
| **Laser Module** | `GPIO Output` | `GPIO 14` | เริ่มต้น `OFF` เสมอ (หากกินกระแส > 20 mA ควรขับผ่าน Transistor/MOSFET) |
| **Power Supply** | `5V External` | `GND` ร่วมกับ ESP32 | แยกแหล่งจ่าย 5V สำหรับ Servo เพื่อกันไฟตกตอนหมุน |

---

## 3. สูตรคำนวณพิกัด 3D Parallax Compensation

กำหนดจุดอ้างอิง `(0, 0, 0)` ที่ **กึ่งกลางเลนส์เว็บแคม** และวัดระยะห่างทางกายภาพจากเลนส์เว็บแคมไปยัง **จุดหมุนหัว Servo** เป็นค่าคงที่ `(OFFSET_X, OFFSET_Y, OFFSET_Z)` หน่วย `cm`:
- `OFFSET_X`: Servo อยู่ทางขวา (`+`) หรือ ซ้าย (`-`) ของกล้อง
- `OFFSET_Y`: Servo อยู่สูง (`+`) หรือ ต่ำ (`-`) กว่ากล้อง
- `OFFSET_Z`: Servo อยู่หน้า (`+`) หรือ หลัง (`-`) กล้อง

### ขั้นตอนคำนวณต่อ 1 เฟรม
1. **เลือกเป้าหมาย (Target Selection)**
   - กรองเฉพาะผลลัพธ์ที่ `score >= 0.50` และเลือกตัวที่ `score` สูงสุด
   - หาจุดศูนย์กลางกรอบ:
     - `cx = (x1 + x2) / 2.0f`
     - `cy = (y1 + y2) / 2.0f`
2. **แปลงพิกัดภาพ (`0..224`) เป็นมุมจากกล้อง (Camera Ray)**
   - `nx = (cx - 112.0f) / 112.0f` (ช่วง `-1.0` ถึง `+1.0`)
   - `ny = (cy - 112.0f) / 112.0f`
   - `theta_x = nx * deg_to_rad(HFOV / 2.0f)` (เว็บแคมทั่วไป `HFOV ≈ 60°`)
   - `theta_y = ny * deg_to_rad(VFOV / 2.0f)` (เว็บแคมทั่วไป `VFOV ≈ 45°`)
3. **คำนวณพิกัด 3 มิติของนกเทียบกับกล้อง**
   - ใช้ระยะ `D = distance_cm` จาก VL53L1X (ถ้า `distance_cm < 0` ให้ใช้ค่า fallback เช่น `150.0f` cm):
     - `Zc = D`
     - `Xc = Zc * tanf(theta_x)`
     - `Yc = -Zc * tanf(theta_y)` *(ติดลบเพราะแกน y ในภาพชี้ลง)*
4. **ย้ายจุดอ้างอิงไปที่หัว Servo แล้วแปลงเป็นมุม Pan / Tilt**
   - `Xs = Xc - OFFSET_X`
   - `Ys = Yc - OFFSET_Y`
   - `Zs = fmaxf(10.0f, Zc - OFFSET_Z)` *(กันค่าติดลบหรือใกล้ศูนย์)*
   - `pan_deg  = PAN_CENTER  + PAN_DIR  * rad_to_deg(atan2f(Xs, Zs))`
   - `tilt_deg = TILT_CENTER + TILT_DIR * rad_to_deg(atan2f(Ys, sqrtf(Xs * Xs + Zs * Zs)))`
   *(โดย `PAN_CENTER = 90°`, `TILT_CENTER = 90°` และ `PAN_DIR`, `TILT_DIR` เป็น `+1` หรือ `-1` ตามทิศการหมุนจริง)*
5. **Smoothing & Safety**
   - **EMA Filter:** `angle = alpha * target + (1.0f - alpha) * prev_angle` (`alpha ≈ 0.30f`)
   - **Angle Clamp:** จำกัดมุมไว้ในช่วงปลอดภัย (เช่น `15°..165°`) กัน Servo ชนกลไก
   - **Hold / Return Home:** หากไม่เจอนกต่อเนื่องเกิน `1.5–2.0` วินาที ให้หมุนกลับ `(90°, 90°)`

---

## 4. เงื่อนไขความปลอดภัย (Laser & INA219 Protection)

- **เปิด Laser (`GPIO 14`) เฉพาะเมื่อครบทุกเงื่อนไข:**
  1. ตรวจเจอนก (`score >= threshold`)
  2. `should_work == true` (ระยะจาก VL53L1X ปลอดภัย $\ge 30\text{ cm}$ และเงื่อนไข gateway ผ่าน)
  3. ระบบไฟเลี้ยง Servo ปกติ (ไม่เกิด Over-current หรือ Under-voltage)
- **INA219 Power Guard:**
  - **Over-current / Stall:** หากกระแสเกินเกณฑ์ (เช่น `> 1800 mA` ต่อเนื่อง) ให้หยุดอัปเดตมุม/คลายตำแหน่ง และปิด Laser ทันที
  - **Under-voltage:** หากแรงดันตกต่ำกว่า `4.2 V` ให้แจ้งเตือนและปิด Laser

---

## 5. Checklist การ Implement ตามไฟล์ในโปรเจกต์

- [ ] **Step 1: อัปเดต `examples/pigeon_detect/main/gateway/sensor_gateway.hpp` และ `sensor_gateway.cpp`**
  - เปลี่ยน `I2C_NUM_0` เป็น `SDA = 4`, `SCL = 5` และปรับ driver ให้รองรับ **VL53L1X v2** (16-bit register, Model ID `0xEA` ที่ `0x010F`)
  - เพิ่ม **INA219** บน `I2C_NUM_1` (`SDA = 8`, `SCL = 9`, addr `0x40`) อ่าน `bus_voltage_v` และ `current_ma`
  - เพิ่มฟังก์ชัน thread-safe สำหรับ Core 1:
    - `float get_latest_distance_cm(void)`
    - `bool get_gateway_should_work(void)`
    - `void get_servo_power_status(float *voltage_v, float *current_ma)`

- [ ] **Step 2: สร้างโมดูล `examples/pigeon_detect/main/turret_control.hpp` และ `turret_control.cpp`**
  - *(ไฟล์ใน `examples/pigeon_detect/main/` จะถูก compile อัตโนมัติตาม `CMakeLists.txt`)*
  - ตั้งค่า `LEDC` PWM 50 Hz สำหรับ `GPIO 15` (Pan) และ `GPIO 16` (Tilt)
  - ตั้งค่า `GPIO 14` สำหรับ Laser (เริ่มต้น `OFF`)
  - Implement ฟังก์ชันคำนวณ 3D Parallax, EMA filter, Clamp, Timeout กลับ Home และ INA219 protection

- [ ] **Step 3: เชื่อมเข้ากับ `examples/pigeon_detect/main/app_main.cpp`**
  - เรียก `turret_init()` ใน `detect_task`
  - หลัง `detect->run(img)` ดึงค่าจาก `sensor_gateway` แล้วเรียก `turret_update(...)`
  - ส่ง telemetry กลับ PC ทาง Serial เช่น:
    `RES:TURRET,<pan>,<tilt>,<laser>,<dist_cm>,<volt>,<ma>`

- [ ] **Step 4: อัปเดต `pc_host/stream_server.py`**
  - เพิ่มการ parse `RES:TURRET,...` ใน `_serial_worker`
  - แสดงค่ามุม Pan/Tilt, สถานะ Laser, ระยะ VL53L1X และไฟ Servo (`V`, `mA`) บนภาพวิดีโอ (`_camera_worker`)

- [ ] **Step 5: ทดสอบและ Calibrate หน้างาน**
  - ทดสอบทิศทางหมุนของ Pan/Tilt (ปรับ `PAN_DIR` / `TILT_DIR` เป็น `+1` หรือ `-1`)
  - วัดค่า `OFFSET_X, OFFSET_Y, OFFSET_Z` จริงและจูน `HFOV, VFOV` ให้จุดแสง Laser ทาบตรงเป้าที่ระยะ ~60 cm และ ~150 cm
