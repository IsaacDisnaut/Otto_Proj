/*
  OttoTouchPlay — หุ่น Otto แบบสัมผัสอย่างเดียว (ไม่ใช้ไมค์)
  บอร์ด Waveshare ESP32-S3-Touch-LCD-1.9 + ลำโพง MAX98357A + servo 6 ตัว

  หน้าตาปกติ: ตากลมสีฟ้ากลอกไปมา
    แตะ 1 ครั้ง   -> เปิดเมนู
    กดค้าง 1 วิ   -> หุ่นจั๊กจี้ หัวเราะ
  เมนู (4 ปุ่ม):
    XO GAME  เล่นโอเอ็กซ์กับหุ่น  (หุ่นชนะ = ดีใจ เต้น พูดเยาะเบาๆ / หุ่นแพ้ = เสียใจ ก้มตัว พูดขอแก้มือ)
    ROOM     แสดงค่าเซนเซอร์จาก Google Sheet แล้วให้ Gemini สรุปเป็นคำพูด
    DANCE    เต้นพร้อมพูด
    TALK     ให้ Gemini เล่ามุก / ให้กำลังใจ / เรื่องน่ารู้ แล้วพูดออกลำโพง
  เสียงพูดทั้งหมดใช้ Gemini TTS ภาษาไทย (ต้องต่อ WiFi) ถ้าไม่มีเน็ต หุ่นยังเล่นเกมและทำท่าได้ แค่ไม่พูด

  Arduino IDE → Tools:
    Board: ESP32S3 Dev Module · USB CDC On Boot: Enabled · Flash Size: 16MB · PSRAM: OPI PSRAM
  ไลบรารี: GFX Library for Arduino 1.5.x · ArduinoJson 7.x   (arduino-esp32 core 3.x)
*/
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <time.h>
#include <ESP_I2S.h>
#include <Arduino_GFX_Library.h>

// ================= WiFi / Gemini =================
#if __has_include("secrets.h")
#include "secrets.h"            // ถ้ามี secrets.h จะใช้ค่าจากไฟล์นั้น
#else
const char* WIFI_SSID     = "PPP15";
const char* WIFI_PASSWORD = "ใส่รหัส WiFi ตรงนี้";
#endif
#ifndef GEMINI_API_KEY           // ใส่ key จริงใน secrets.h:  #define GEMINI_API_KEY "..."
#define GEMINI_API_KEY ""
#endif
#ifndef SHEET_URL                // Web app URL ของ Apps Script (sheet_doGet.gs) ว่างได้
#define SHEET_URL ""
#endif
#define GEMINI_TEXT_MODEL "gemini-3.8-flash"
#define GEMINI_TTS_MODEL  "gemini-3.8-flash-tts"
#define GEMINI_VOICE      "Kore"

// ================= เปิด/ปิดแต่ละส่วน =================
#define USE_WIFI    1
#define USE_SPEAKER 1
#define USE_SERVO   1

// ================= ขา (ตาม pinout Waveshare) =================
#define PIN_SPK_BCLK  16    // MAX98357A BCLK (ตามสายจริงที่ทดสอบแล้ว)
#define PIN_SPK_LRC   2     // MAX98357A LRC
#define PIN_SPK_DIN   15    // MAX98357A DIN
//                        ขาซ้าย ขาขวา เท้าซ้าย เท้าขวา แขนซ้าย แขนขวา
const int SERVO_PIN[6]  = {17,   39,    18,     38,     21,     41};
const int SERVO_HOME[6] = {90,   90,    90,     90,     135,    45};   // มุมจริงตอนยืน (แขนแนบตัว)
const int SERVO_TRIM[6] = {0,    0,     0,      0,      0,      0};
const int SERVO_DIR[6]  = {1,    1,     1,      1,      -1,     1};    // แขนซ้าย GPIO21 กลับทิศ

// ทัชสกรีน: ถ้าแตะแล้วตำแหน่งไม่ตรง ลองสลับค่าเหล่านี้ (ดูพิกัดใน Serial Monitor)
#define TOUCH_SWAP_XY  1
#define TOUCH_FLIP_X   0
#define TOUCH_FLIP_Y   1

const float SPK_GAIN   = 0.7;    // ความดังลำโพง
const int   TTS_RATE   = 24000;
const float XO_MISTAKE = 0.30;   // โอกาสที่หุ่นเดินพลาด (0 = ไม่มีวันแพ้, 1 = เดินมั่ว)

// ================= ขาจอ/ทัช (ของบอร์ด) =================
#define PIN_LCD_SCLK 10
#define PIN_LCD_MOSI 13
#define PIN_LCD_CS   12
#define PIN_LCD_DC   11
#define PIN_LCD_RST   9
#define PIN_LCD_BL   14
#define PIN_TP_SDA   47
#define PIN_TP_SCL   48
#define TP_ADDR    0x15

// ================= ชนิดข้อมูล =================
enum Screen { SC_EYES, SC_MENU, SC_GAME, SC_ROOM, SC_SHOW };
enum Face   { F_IDLE, F_HAPPY, F_SAD, F_THINK, F_TALK, F_DANCE, F_LAUGH, F_SURPRISE };
enum Job    { J_NONE, J_SAY, J_ASK, J_ROOM };
struct Pose { int8_t a[6]; uint16_t ms; };
struct Btn  { int x, y, w, h; const char *label; uint16_t col; };

// ================= จอ =================
Arduino_DataBus *bus = new Arduino_ESP32SPI(PIN_LCD_DC, PIN_LCD_CS, PIN_LCD_SCLK, PIN_LCD_MOSI, GFX_NOT_DEFINED);
Arduino_GFX *panel   = new Arduino_ST7789(bus, PIN_LCD_RST, 1, true, 170, 320, 35, 0, 35, 0);
Arduino_GFX *gfx     = new Arduino_Canvas(320, 170, panel);
const int W = 320, H = 170;
#define C565(r, g, b) (uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3))
const uint16_t COL_BG    = C565(0, 0, 0);
const uint16_t COL_EYE   = C565(150, 225, 255);
const uint16_t COL_EYE_D = C565(70, 130, 170);
const uint16_t COL_INK   = C565(236, 235, 255);
const uint16_t COL_GOLD  = C565(255, 209, 102);
const uint16_t COL_PINK  = C565(255, 130, 165);
const uint16_t COL_BAD   = C565(255, 90, 110);
const uint16_t COL_PANEL = C565(18, 28, 40);
const uint16_t COL_LINE  = C565(50, 70, 95);

// ================= บทพูด =================
const char *L_GREET[]   = {"สวัสดีครับ ผมออตโต้ แตะหน้าจอผมเพื่อเปิดเมนูได้เลยครับ",
                           "หวัดดีครับ วันนี้มาเล่นกับผมไหมครับ",
                           "ออตโต้พร้อมแล้วครับ แตะจอได้เลย"};
const char *L_MENU[]    = {"จะเล่นอะไรดีครับ", "เลือกได้เลยครับ", "อยากให้ผมทำอะไรครับ"};
const char *L_START[]   = {"มาเล่นโอเอ็กซ์กันครับ คุณเป็นกากบาท เริ่มก่อนเลย",
                           "ผมไม่ยอมแพ้ง่ายๆ นะ เชิญเริ่มก่อนครับ",
                           "ตานี้ผมเอาจริงแล้วนะ เริ่มเลยครับ"};
const char *L_WIN[]     = {"เย้ ผมชนะแล้ว", "ฮ่าๆ ผมเก่งใช่ไหมล่ะครับ", "ชนะแล้วครับ อีกตาไหม",
                           "ผมดูทางออกแล้ว ชนะไปเลย"};
const char *L_LOSE[]    = {"แย่จัง ผมแพ้ซะแล้ว", "เก่งมากเลยครับ ผมยอมแล้ว", "ฮือ ขอแก้มืออีกตานะครับ",
                           "ไม่น่าเลย ผมเผลอไปตาเดียวเอง"};
const char *L_DRAW[]    = {"เสมอกันครับ สูสีมาก", "ไม่มีใครชนะ งั้นอีกตาไหมครับ", "เสมอ เก่งพอๆ กันเลยครับ"};
const char *L_MYTURN[]  = {"ตาผมบ้างนะ", "ขอคิดแป๊บนึง", "ผมลงตรงนี้"};
const char *L_DANCE[]   = {"ดูท่าเต้นของผมนะครับ", "เปิดเพลงเลยครับ", "ขอโชว์หน่อยนะ"};
const char *L_TICKLE[]  = {"จั๊กจี้ครับ ฮ่าๆ", "อย่ากดนานสิครับ", "ฮ่าๆ หยุดก่อน"};
const char *L_NOSHEET[] = {"ตอนนี้ผมยังดึงข้อมูลเซนเซอร์ไม่ได้ครับ"};
const char *TALK_PROMPTS[] = {
  "เล่ามุกตลกสั้นๆ เกี่ยวกับหุ่นยนต์หรือวิศวกร 1 มุก",
  "พูดให้กำลังใจนักศึกษาที่กำลังทำโปรเจกต์อยู่ สั้นๆ",
  "เล่าเรื่องน่ารู้สั้นๆ เกี่ยวกับหุ่นยนต์หรือ IoT 1 เรื่อง",
  "แนะนำวิธีดูแลอากาศในห้องให้ดีต่อสุขภาพ 1 ข้อ",
  "ชวนผู้ใช้ลุกขึ้นยืดเส้นยืดสายแบบน่ารักๆ"};
const char *PERSONA =
  "คุณคือ ออตโต้ หุ่นยนต์ตัวเล็กประจำห้องในอาคาร FIBO มจธ. พูดภาษาไทย ผู้ชาย ลงท้ายด้วยครับ "
  "ตอบสั้น 1-2 ประโยค เป็นกันเอง เหมาะกับการอ่านออกเสียง ห้ามใช้อีโมจิ สัญลักษณ์ หรือตัวเลขในวงเล็บ "
  "ถ้าได้ข้อมูลเซนเซอร์ ให้ตอบจากข้อมูลจริงเท่านั้น ห้ามแต่งตัวเลข "
  "(CO2 เกิน 1000 ppm ควรระบายอากาศ, PM2.5 เกิน 37.5 ไม่ดีต่อสุขภาพ, ร้อนเกิน 33 องศาควรดื่มน้ำ)";
#define PICK(arr) arr[random(sizeof(arr) / sizeof(arr[0]))]

// ================= ท่าทาง (องศาที่เบี่ยงจาก SERVO_HOME, แขน + = ยกขึ้น) =================
const Pose MV_HOME[]  = {{{0, 0, 0, 0, 0, 0}, 400}};
const Pose MV_DANCE[] = {
  {{0, 0, 25, 25, 60, 0}, 250}, {{0, 0, -25, -25, 0, 60}, 250},
  {{0, 0, 25, 25, 60, 0}, 250}, {{0, 0, -25, -25, 0, 60}, 250},
  {{30, -30, 0, 0, 80, 80}, 300}, {{-30, 30, 0, 0, 30, 30}, 300},
  {{30, -30, 0, 0, 80, 80}, 300}, {{-30, 30, 0, 0, 30, 30}, 300},
  {{20, 20, 20, 20, 60, 60}, 300}, {{-20, -20, -20, -20, 0, 0}, 300}, {{0, 0, 0, 0, 0, 0}, 400}};
const Pose MV_WIN[]   = {
  {{0, 0, 0, 0, 110, 110}, 300}, {{0, 0, 15, -15, 80, 110}, 200}, {{0, 0, -15, 15, 110, 80}, 200},
  {{0, 0, 15, -15, 80, 110}, 200}, {{0, 0, -15, 15, 110, 80}, 200}, {{0, 0, 0, 0, 0, 0}, 400}};
const Pose MV_LOSE[]  = {
  {{0, 0, 15, 15, 20, 20}, 500}, {{12, 12, 15, 15, 20, 20}, 500}, {{-12, -12, 15, 15, 20, 20}, 500},
  {{0, 0, 0, 0, 0, 0}, 600}};
const Pose MV_HAPPY[] = {{{0, 0, 12, -12, 40, 40}, 180}, {{0, 0, 0, 0, 0, 0}, 180},
                         {{0, 0, 12, -12, 40, 40}, 180}, {{0, 0, 0, 0, 0, 0}, 180}};
const Pose MV_WAVE[]  = {{{0, 0, 0, 0, 0, 100}, 350}, {{0, 0, 0, 0, 0, 70}, 200}, {{0, 0, 0, 0, 0, 110}, 200},
                         {{0, 0, 0, 0, 0, 70}, 200}, {{0, 0, 0, 0, 0, 110}, 200}, {{0, 0, 0, 0, 0, 0}, 400}};
const Pose MV_THINK[] = {{{0, 0, 0, 0, 0, 60}, 300}, {{0, 0, 0, 0, 0, 0}, 300}};
#define MOVE(m) m, (int)(sizeof(m) / sizeof(m[0]))

// ================= สถานะ =================
Screen   screen = SC_EYES;
uint32_t screenAt = 0;
Face     showFace = F_IDLE;
uint32_t showUntil = 0;
I2SClass spk;
volatile Job jobType = J_NONE;
volatile bool speaking = false, jobBusy = false;
String   jobText;
String   pendingSay;              // ประโยคที่รอพูดต่อ (ถ้ากำลังพูดอยู่)
String   sheetJson;
uint32_t sheetAt = 0;

float curPos[6] = {0}, fromPos[6] = {0};
int   lastWritten[6] = {-999, -999, -999, -999, -999, -999};
const Pose *curMove = nullptr;
int   curLen = 0, curIdx = 0;
uint32_t segStart = 0;

// เกม XO: 0 = ว่าง, 1 = คน (X), 2 = หุ่น (O)
int8_t   board[9];
int      xoResult = 0;          // 0 = ยังเล่นอยู่, 1 = คนชนะ, 2 = หุ่นชนะ, 3 = เสมอ
int      winLine[3] = {-1, -1, -1};
bool     robotTurn = false;
uint32_t robotMoveAt = 0;
int      scoreYou = 0, scoreBot = 0;

int16_t  lastTX = -1, lastTY = -1;
uint32_t lastTouchShow = 0;

// ================= servo (PWM ในตัวชิป) =================
void writeServo(int i, float deg) {
  if (!USE_SERVO) return;
  int v = constrain((int)lroundf(SERVO_HOME[i] + SERVO_TRIM[i] + SERVO_DIR[i] * deg), 0, 180);
  if (v == lastWritten[i]) return;
  uint32_t us = 500 + (uint32_t)v * 1900 / 180;
  ledcWrite(SERVO_PIN[i], us * 16383 / 20000);
  lastWritten[i] = v;
}
void startMove(const Pose *m, int n) {
  curMove = m; curLen = n; curIdx = 0; segStart = millis();
  for (int i = 0; i < 6; i++) fromPos[i] = curPos[i];
}
void updateServos() {
  if (!curMove) return;
  const Pose &p = curMove[curIdx];
  float k = (millis() - segStart) / (float)(p.ms ? p.ms : 1);
  if (k > 1) k = 1;
  float e = k * k * (3 - 2 * k);
  for (int i = 0; i < 6; i++) { curPos[i] = fromPos[i] + (p.a[i] - fromPos[i]) * e; writeServo(i, curPos[i]); }
  if (k >= 1) {
    for (int i = 0; i < 6; i++) fromPos[i] = curPos[i] = p.a[i];
    segStart = millis();
    if (++curIdx >= curLen) curMove = nullptr;
  }
}

// ================= ทัช CST816 (อ่านพิกัด) =================
bool readTouch(int16_t &x, int16_t &y) {
  Wire.beginTransmission(TP_ADDR);
  Wire.write(0x02);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(TP_ADDR, 5) != 5) return false;
  uint8_t n = Wire.read() & 0x0F;
  uint8_t xh = Wire.read(), xl = Wire.read(), yh = Wire.read(), yl = Wire.read();
  if (!n) return false;
  int rx = ((xh & 0x0F) << 8) | xl;     // แกนของแผงจอแนวตั้ง 0..169
  int ry = ((yh & 0x0F) << 8) | yl;     // 0..319
  int sx = TOUCH_SWAP_XY ? ry : rx;
  int sy = TOUCH_SWAP_XY ? rx : ry;
  if (TOUCH_FLIP_X) sx = W - 1 - sx;
  if (TOUCH_FLIP_Y) sy = H - 1 - sy;
  x = constrain(sx, 0, W - 1); y = constrain(sy, 0, H - 1);
  return true;
}

// ================= WiFi =================
uint32_t wifiTryMs = 0;
void startWifi() { WiFi.disconnect(true); delay(100); WiFi.begin(WIFI_SSID, WIFI_PASSWORD); wifiTryMs = millis(); }
void ensureWifi() {
  if (!USE_WIFI) return;
  static bool wasUp = false;
  bool up = WiFi.status() == WL_CONNECTED;
  if (up && !wasUp) Serial.printf("[WiFi] connected %s\n", WiFi.localIP().toString().c_str());
  wasUp = up;
  if (!up && millis() - wifiTryMs > 15000) startWifi();
}
bool online() { return USE_WIFI && WiFi.status() == WL_CONNECTED; }

// ================= Google Sheet =================
void fetchSheet(bool force) {
  if (!SHEET_URL[0] || !online()) return;
  if (!force && sheetAt && millis() - sheetAt < 60000) return;
  WiFiClientSecure c; c.setInsecure();
  HTTPClient http;
  http.setTimeout(10000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (http.begin(c, SHEET_URL)) {
    int code = http.GET();
    if (code == 200) { sheetJson = http.getString(); if (sheetJson.length() > 3000) sheetJson = sheetJson.substring(0, 3000); sheetAt = millis(); }
    Serial.printf("[SHEET] %d %s\n", code, sheetJson.c_str());
    http.end();
  }
}

// ================= Gemini: ข้อความ =================
String geminiText(const String &prompt) {
  JsonDocument req;
  req["systemInstruction"]["parts"][0]["text"] = PERSONA;
  req["contents"][0]["role"] = "user";
  req["contents"][0]["parts"][0]["text"] = prompt;
  req["generationConfig"]["maxOutputTokens"] = 1024;
  req["generationConfig"]["temperature"] = 0.9;
  String body; serializeJson(req, body);
  WiFiClientSecure c; c.setInsecure();
  HTTPClient http;
  http.setTimeout(30000);
  String url = String("https://generativelanguage.googleapis.com/v1beta/models/") + GEMINI_TEXT_MODEL + ":generateContent";
  String text;
  if (http.begin(c, url)) {
    http.addHeader("Content-Type", "application/json");
    http.addHeader("x-goog-api-key", GEMINI_API_KEY);
    int code = http.POST(body);
    String resp = http.getString();
    http.end();
    Serial.printf("[GEMINI] %d\n", code);
    if (code != 200) { Serial.println(resp.substring(0, 300)); return ""; }
    JsonDocument d;
    if (deserializeJson(d, resp)) return "";
    for (JsonObject part : d["candidates"][0]["content"]["parts"].as<JsonArray>())
      if (!(part["thought"] | false)) text += (const char *)(part["text"] | "");
  }
  text.trim();
  Serial.printf("[GEMINI] %s\n", text.c_str());
  return text;
}

// ================= Gemini TTS: ถอด base64 ระหว่างดาวน์โหลดแล้วเล่นทันที =================
class TtsSink : public Stream {
 public:
  void reset() { st = 0; mi = 0; q = 0; hdr = 0; odd = -1; n = 0; bytes = 0; }
  size_t write(uint8_t ch) override { feed((char)ch); return 1; }
  size_t write(const uint8_t *b, size_t len) override { for (size_t i = 0; i < len; i++) feed((char)b[i]); return len; }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flushOut() { if (n) { spk.write((uint8_t *)buf, n * 2); n = 0; } }
  uint32_t bytes;
 private:
  int st, mi, q, odd, n; uint32_t hdr;
  char quad[4]; uint8_t head[4];
  int16_t buf[256];
  static int dec(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
  }
  void feed(char c) {
    static const char key[] = "\"data\"";
    if (st == 0) { mi = (c == key[mi]) ? mi + 1 : (c == key[0] ? 1 : 0); if (mi == 6) st = 1; return; }
    if (st == 1) { if (c == '"') st = 2; return; }
    if (st == 2) {
      if (c == '"') { st = 3; return; }
      int v = dec(c); if (v < 0) return;
      quad[q++] = (char)v;
      if (q == 4) {
        out((quad[0] << 2) | (quad[1] >> 4));
        out(((quad[1] & 15) << 4) | (quad[2] >> 2));
        out(((quad[2] & 3) << 6) | quad[3]);
        q = 0;
      }
    }
  }
  void out(int b) {
    b &= 0xFF; bytes++;
    if (hdr < 44) {                       // ข้ามหัว WAV ถ้ามี
      if (hdr < 4) head[hdr] = (uint8_t)b;
      hdr++;
      if (hdr == 4 && memcmp(head, "RIFF", 4) != 0) { for (int i = 0; i < 4; i++) pcm(head[i]); hdr = 44; }
      return;
    }
    pcm((uint8_t)b);
  }
  void pcm(uint8_t b) {
    if (odd < 0) { odd = b; return; }
    int16_t s = (int16_t)(odd | (b << 8)); odd = -1;
    buf[n++] = (int16_t)(s * SPK_GAIN);
    if (n == 256) { spk.write((uint8_t *)buf, sizeof buf); n = 0; }
  }
};
TtsSink tts;

int ttsRequest(const String &text, bool newFormat) {
  JsonDocument req;
  req["contents"][0]["role"] = "user";
  req["contents"][0]["parts"][0]["text"] = text;
  req["generationConfig"]["responseModalities"][0] = "AUDIO";
  if (newFormat) req["generationConfig"]["speechConfig"]["voiceConfig"]["voice"] = GEMINI_VOICE;
  else req["generationConfig"]["speechConfig"]["voiceConfig"]["prebuiltVoiceConfig"]["voiceName"] = GEMINI_VOICE;
  String body; serializeJson(req, body);
  WiFiClientSecure c; c.setInsecure();
  HTTPClient http;
  http.setTimeout(30000);
  String url = String("https://generativelanguage.googleapis.com/v1beta/models/") + GEMINI_TTS_MODEL + ":generateContent";
  int code = -1;
  if (http.begin(c, url)) {
    http.addHeader("Content-Type", "application/json");
    http.addHeader("x-goog-api-key", GEMINI_API_KEY);
    code = http.POST(body);
    if (code == 200) { speaking = true; tts.reset(); http.writeToStream(&tts); tts.flushOut(); }
    else Serial.printf("[TTS] %d %s\n", code, http.getString().substring(0, 300).c_str());
    http.end();
  }
  return code;
}

void speakNow(const String &text) {
  if (!USE_SPEAKER || !online() || !text.length()) return;
  Serial.printf("[SAY] %s\n", text.c_str());
  int code = ttsRequest(text, true);
  if (code == 400) code = ttsRequest(text, false);
  static int16_t z[256] = {0};
  for (int i = 0; i < 6; i++) spk.write((uint8_t *)z, sizeof z);
  speaking = false;
}

// งานเสียง/เน็ตทำใน task แยก หน้าจอจะได้ไม่ค้าง
void netTask(void *) {
  for (;;) {
    Job j = jobType;
    if (j == J_NONE) {
      if (pendingSay.length()) { jobText = pendingSay; pendingSay = ""; jobType = J_SAY; }
      else vTaskDelay(10);
      continue;
    }
    jobBusy = true;
    String t = jobText;
    jobType = J_NONE;
    if (j == J_SAY) speakNow(t);
    else if (j == J_ASK) { String r = online() ? geminiText(t) : ""; speakNow(r); }
    else if (j == J_ROOM) {
      fetchSheet(true);
      if (!sheetJson.length()) speakNow(PICK(L_NOSHEET));
      else {
        String r = geminiText(String("สรุปสภาพห้องจากข้อมูลเซนเซอร์นี้ให้ฟังสั้นๆ 2 ประโยค บอกว่าดีหรือควรระวังอะไร: ") + sheetJson);
        speakNow(r);
      }
    }
    jobBusy = false;
  }
}
void say(const char *line) {
  if (jobBusy || jobType != J_NONE) { pendingSay = line; return; }   // กำลังพูดอยู่: เก็บไว้พูดต่อ
  jobText = line; jobType = J_SAY;
}
void ask(const char *prompt, Job j) { if (jobBusy || jobType != J_NONE) return; jobText = prompt; jobType = j; }

// ================= XO =================
const int LINES[8][3] = {{0,1,2},{3,4,5},{6,7,8},{0,3,6},{1,4,7},{2,5,8},{0,4,8},{2,4,6}};
int winnerOf(const int8_t *b, int *line) {
  for (auto &L : LINES)
    if (b[L[0]] && b[L[0]] == b[L[1]] && b[L[1]] == b[L[2]]) {
      if (line) { line[0] = L[0]; line[1] = L[1]; line[2] = L[2]; }
      return b[L[0]];
    }
  for (int i = 0; i < 9; i++) if (!b[i]) return 0;
  return 3;
}
int minimax(int8_t *b, bool botTurn, int depth) {
  int w = winnerOf(b, nullptr);
  if (w == 2) return 10 - depth;
  if (w == 1) return depth - 10;
  if (w == 3) return 0;
  int best = botTurn ? -100 : 100;
  for (int i = 0; i < 9; i++) if (!b[i]) {
    b[i] = botTurn ? 2 : 1;
    int s = minimax(b, !botTurn, depth + 1);
    b[i] = 0;
    best = botTurn ? max(best, s) : min(best, s);
  }
  return best;
}
int robotChoose() {
  int empty[9], ne = 0;
  for (int i = 0; i < 9; i++) if (!board[i]) empty[ne++] = i;
  if (!ne) return -1;
  if (random(1000) < XO_MISTAKE * 1000) return empty[random(ne)];   // เดินพลาดบ้าง จะได้แพ้ได้
  int best = -100, pick[9], np = 0;
  for (int k = 0; k < ne; k++) {
    int i = empty[k];
    board[i] = 2;
    int s = minimax(board, false, 1);
    board[i] = 0;
    if (s > best) { best = s; np = 0; }
    if (s == best) pick[np++] = i;
  }
  return pick[random(np)];
}
void newGame() {
  memset(board, 0, sizeof board);
  xoResult = 0; winLine[0] = winLine[1] = winLine[2] = -1;
  robotTurn = false;
  screen = SC_GAME; screenAt = millis();
  say(PICK(L_START));
}
void checkGameEnd() {
  int w = winnerOf(board, winLine);
  if (!w) return;
  xoResult = w;
  if (w == 2) { scoreBot++; startMove(MOVE(MV_WIN));  say(PICK(L_WIN)); }
  else if (w == 1) { scoreYou++; startMove(MOVE(MV_LOSE)); say(PICK(L_LOSE)); }
  else { startMove(MOVE(MV_HAPPY)); say(PICK(L_DRAW)); }
}

// ================= วาด =================
float lookX = 0, lookY = 0, lookTX = 0, lookTY = 0;
uint32_t nextLook = 0, nextBlink = 2500, blinkStart = 0;
const int EL = 104, ER = 216, EY = 100, ER0 = 42;

void updateGaze(uint32_t t) {
  if (t > nextLook) {
    lookTX = random(-100, 101) / 100.0f; lookTY = random(-80, 81) / 100.0f;
    if (random(3) == 0) { lookTX = 0; lookTY = 0; }
    nextLook = t + 1200 + random(2200);
  }
  if (t > nextBlink) { blinkStart = t; nextBlink = t + 2500 + random(3500); if (random(5) == 0) nextBlink = t + 350; }
  lookX += (lookTX - lookX) * 0.2f; lookY += (lookTY - lookY) * 0.2f;
}
float blinkOpen(uint32_t t) {
  uint32_t d = t - blinkStart;
  if (blinkStart == 0 || d > 160) return 1.0f;
  return fabsf(1 - 2 * (d / 160.0f)) * 0.9f + 0.1f;
}
void eyeBlob(int cx, int cy, int r, float open) {
  int ry = (int)(r * open);
  if (ry < 5) gfx->fillRoundRect(cx - r, cy - 4, 2 * r, 8, 4, COL_EYE);
  else gfx->fillEllipse(cx, cy, r, ry, COL_EYE);
}
void eyeHappy(int cx, int cy, int r) { gfx->fillArc(cx, cy + r / 2, r, r - r / 3, 200, 340, COL_EYE); }
void eyeSad(int cx, int cy, int r, bool left) {
  gfx->fillEllipse(cx, cy, r, r, COL_EYE);
  if (left) gfx->fillTriangle(cx - r - 4, cy - r - 4, cx + r / 2, cy - r - 4, cx - r - 4, cy + 2, COL_BG);
  else      gfx->fillTriangle(cx + r + 4, cy - r - 4, cx - r / 2, cy - r - 4, cx + r + 4, cy + 2, COL_BG);
}

// วาดคู่ตาตามอารมณ์ ที่ตำแหน่ง/ขนาดใดก็ได้ (ใช้ทั้งหน้าใหญ่และตาเล็กในหน้าเกม)
void drawFace(Face f, int lx, int rx, int cy, int r, uint32_t t) {
  switch (f) {
    case F_HAPPY: case F_DANCE: case F_LAUGH: {
      int bob = (f == F_IDLE) ? 0 : (int)(r / 7.0f * sinf(t / 110.0f));
      if (f == F_LAUGH) bob = (int)(r / 10.0f * sinf(t / 60.0f));
      eyeHappy(lx, cy + bob, r); eyeHappy(rx, cy - bob, r);
      gfx->fillEllipse(lx, cy + r + r / 4, r / 2.6, r / 7, COL_PINK);
      gfx->fillEllipse(rx, cy + r + r / 4, r / 2.6, r / 7, COL_PINK);
      break;
    }
    case F_SAD:
      eyeSad(lx, cy + r / 6, r, true); eyeSad(rx, cy + r / 6, r, false);
      gfx->fillEllipse(rx + r / 2, cy + r + 2 + (t / 40) % (r / 2), r / 8, r / 5, COL_EYE_D);   // น้ำตา
      break;
    case F_THINK: {
      float k = 0.7f + 0.2f * sinf(t / 300.0f);
      gfx->fillEllipse(lx + (int)(k * r / 3), cy - r / 4, r, r - r / 6, COL_EYE);
      gfx->fillEllipse(rx + (int)(k * r / 3), cy - r / 4, r, r - r / 6, COL_EYE);
      break;
    }
    case F_SURPRISE:
      gfx->fillEllipse(lx, cy, r + r / 8, r + r / 8, COL_EYE); gfx->fillEllipse(rx, cy, r + r / 8, r + r / 8, COL_EYE);
      break;
    default: {
      float o = blinkOpen(t);
      int dx = (int)(lookX * r / 3), dy = (int)(lookY * r / 4.5f);
      eyeBlob(lx + dx, cy + dy, r, o); eyeBlob(rx + dx, cy + dy, r, o);
    }
  }
}
void printCentered(const char *s, int cx, int y, int size, uint16_t col) {
  int16_t bx, by; uint16_t bw, bh;
  gfx->setTextSize(size); gfx->getTextBounds(s, 0, 0, &bx, &by, &bw, &bh);
  gfx->setTextColor(col); gfx->setCursor(cx - bw / 2, y); gfx->print(s);
}
void drawTopBar(uint32_t t) {
  struct tm ti; char buf[8] = "--:--";
  if (getLocalTime(&ti, 0)) strftime(buf, sizeof buf, "%H:%M", &ti);
  printCentered(buf, W / 2, 6, 2, COL_INK);
  uint16_t c = online() ? COL_EYE_D : ((t / 400) % 2 ? COL_BAD : COL_BG);
  for (int i = 0; i < 3; i++) gfx->fillRect(14 + i * 5, 16 - i * 4, 3, 4 + i * 4, c);
  if (speaking) for (int i = 0; i < 3; i++) {                                    // ลำโพงกำลังพูด
    int h = 3 + (int)(5 * (0.5f + 0.5f * sinf(t / 80.0f + i)));
    gfx->fillRect(W - 30 + i * 6, 14 - h / 2, 4, h, COL_EYE);
  }
}
void talkBars(uint32_t t) {
  if (!speaking) return;
  for (int i = 0; i < 7; i++) {
    int h = 4 + (int)(10 * (0.5f + 0.5f * sinf(t / 70.0f + i * 1.3f)));
    gfx->fillRoundRect(W / 2 - 31 + i * 9, 164 - h, 6, h, 2, COL_EYE);
  }
}

// ---- เมนู ----
const Btn MENU[4] = {{8, 28, 148, 64, "XO GAME", C565(255, 209, 102)},
                     {164, 28, 148, 64, "ROOM", C565(126, 224, 138)},
                     {8, 98, 148, 64, "DANCE", C565(255, 130, 165)},
                     {164, 98, 148, 64, "TALK", C565(150, 225, 255)}};
bool inBtn(const Btn &b, int x, int y) { return x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h; }
void drawBtn(const Btn &b) {
  gfx->fillRoundRect(b.x, b.y, b.w, b.h, 12, COL_PANEL);
  gfx->drawRoundRect(b.x, b.y, b.w, b.h, 12, b.col);
  printCentered(b.label, b.x + b.w / 2, b.y + b.h / 2 - 8, 2, b.col);
}
void drawMenu(uint32_t t) {
  printCentered("MENU", W / 2, 6, 2, COL_INK);
  for (auto &b : MENU) drawBtn(b);
}

// ---- เกม ----
const int GX = 8, GY = 8, CELL = 51;
const Btn BTN_AGAIN = {176, 104, 136, 28, "AGAIN", C565(255, 209, 102)};
const Btn BTN_MENU  = {176, 136, 136, 28, "MENU", C565(150, 225, 255)};
void drawX(int cx, int cy, int s, uint16_t c) {
  for (int k = -2; k <= 2; k++) {
    gfx->drawLine(cx - s + k, cy - s, cx + s + k, cy + s, c);
    gfx->drawLine(cx + s + k, cy - s, cx - s + k, cy + s, c);
  }
}
void drawGame(uint32_t t) {
  gfx->fillRoundRect(GX - 4, GY - 4, CELL * 3 + 8, CELL * 3 + 8, 10, COL_PANEL);
  for (int i = 1; i < 3; i++) {
    gfx->fillRect(GX + i * CELL - 1, GY + 4, 3, CELL * 3 - 8, COL_LINE);
    gfx->fillRect(GX + 4, GY + i * CELL - 1, CELL * 3 - 8, 3, COL_LINE);
  }
  for (int i = 0; i < 9; i++) {
    int cx = GX + (i % 3) * CELL + CELL / 2, cy = GY + (i / 3) * CELL + CELL / 2;
    bool hl = (i == winLine[0] || i == winLine[1] || i == winLine[2]) && xoResult && xoResult != 3;
    if (hl && (t / 250) % 2) gfx->fillRoundRect(cx - CELL / 2 + 4, cy - CELL / 2 + 4, CELL - 8, CELL - 8, 8, C565(40, 55, 75));
    if (board[i] == 1) drawX(cx, cy, 14, COL_GOLD);
    if (board[i] == 2) { gfx->fillCircle(cx, cy, 17, COL_EYE); gfx->fillCircle(cx, cy, 11, hl && (t / 250) % 2 ? C565(40, 55, 75) : COL_PANEL); }
  }
  // ฝั่งขวา: ตาหุ่น + สถานะ + คะแนน
  Face f = F_IDLE;
  const char *msg = "YOUR TURN";
  uint16_t mc = COL_GOLD;
  if (xoResult == 2) { f = F_HAPPY; msg = "I WIN!"; mc = COL_EYE; }
  else if (xoResult == 1) { f = F_SAD; msg = "YOU WIN"; mc = COL_GOLD; }
  else if (xoResult == 3) { f = F_SURPRISE; msg = "DRAW"; mc = COL_INK; }
  else if (robotTurn) { f = F_THINK; msg = "MY TURN"; mc = COL_EYE; }
  drawFace(f, 216, 272, 34, 20, t);
  printCentered(msg, 244, 66, 2, mc);
  char sc[24]; snprintf(sc, sizeof sc, "YOU %d : %d OTTO", scoreYou, scoreBot);
  printCentered(sc, 244, 88, 1, COL_EYE_D);
  if (xoResult) { drawBtn(BTN_AGAIN); drawBtn(BTN_MENU); }
  else printCentered("tap a square", 244, 150, 1, COL_EYE_D);
}

// ---- หน้าค่าห้อง ----
float pickVal(JsonObject o, const char *const *keys, int nk) {
  for (JsonPair kv : o) {
    String k = kv.key().c_str(); k.toLowerCase();
    for (int i = 0; i < nk; i++) if (k.indexOf(keys[i]) >= 0) {
      JsonVariant v = kv.value();
      if (v.is<float>()) return v.as<float>();
      if (v.is<const char *>()) { String s = v.as<const char *>(); if (s.length()) return s.toFloat(); }
    }
  }
  return NAN;
}
void tile(int x, int y, const char *label, float v, int dec, const char *unit, bool bad) {
  gfx->fillRoundRect(x, y, 150, 64, 10, COL_PANEL);
  gfx->setTextSize(1); gfx->setTextColor(COL_EYE_D); gfx->setCursor(x + 10, y + 8); gfx->print(label);
  gfx->setTextSize(3); gfx->setTextColor(bad ? COL_BAD : COL_EYE); gfx->setCursor(x + 10, y + 26);
  if (isnan(v)) gfx->print("--"); else gfx->print(v, dec);
  gfx->setTextSize(1); gfx->setTextColor(COL_INK); gfx->print(" "); gfx->print(unit);
}
void drawRoom(uint32_t t) {
  JsonDocument d; JsonObject o;
  if (sheetJson.length() && !deserializeJson(d, sheetJson)) o = d["latest"].isNull() ? d.as<JsonObject>() : d["latest"].as<JsonObject>();
  static const char *const kT[] = {"temp"}, *const kH[] = {"rh", "hum"}, *const kC[] = {"co2"}, *const kP[] = {"pm25", "pm2_5", "pm2.5"};
  float tv = o.isNull() ? NAN : pickVal(o, kT, 1), hv = o.isNull() ? NAN : pickVal(o, kH, 2);
  float cv = o.isNull() ? NAN : pickVal(o, kC, 1), pv = o.isNull() ? NAN : pickVal(o, kP, 3);
  printCentered(jobBusy && !speaking ? "LOADING..." : "ROOM NOW", W / 2, 4, 2, COL_INK);
  tile(8, 26, "TEMPERATURE", tv, 1, "C", !isnan(tv) && (tv >= 33 || tv <= 20));
  tile(162, 26, "HUMIDITY", hv, 0, "%", !isnan(hv) && hv >= 75);
  tile(8, 98, "CO2", cv, 0, "ppm", !isnan(cv) && cv >= 1000);
  tile(162, 98, "PM2.5", pv, 1, "ug/m3", !isnan(pv) && pv >= 37.5);
}

void render() {
  uint32_t t = millis();
  updateGaze(t);
  gfx->fillScreen(COL_BG);
  switch (screen) {
    case SC_MENU: drawMenu(t); break;
    case SC_GAME: drawGame(t); break;
    case SC_ROOM: drawRoom(t); break;
    case SC_SHOW: {
      Face f = showFace;
      if (f == F_TALK) f = (jobBusy && !speaking) ? F_THINK : F_IDLE;
      drawFace(f, EL, ER, EY, ER0, t);
      drawTopBar(t); talkBars(t);
      break;
    }
    default:
      drawFace(F_IDLE, EL, ER, EY, ER0, t);
      drawTopBar(t); talkBars(t);
  }
  if (lastTouchShow && t - lastTouchShow < 250) gfx->fillCircle(lastTX, lastTY, 4, COL_PINK);  // จุดที่แตะ
  gfx->flush();
}

// ================= จัดการการแตะ =================
void goScreen(Screen s) { screen = s; screenAt = millis(); }
void showReaction(Face f, uint32_t ms) { showFace = f; showUntil = millis() + ms; goScreen(SC_SHOW); }

void onTap(int x, int y) {
  Serial.printf("[TOUCH] %d,%d screen %d\n", x, y, screen);
  lastTX = x; lastTY = y; lastTouchShow = millis();
  switch (screen) {
    case SC_EYES:
      goScreen(SC_MENU);
      if (random(3) == 0) say(PICK(L_MENU));
      break;
    case SC_MENU:
      if (inBtn(MENU[0], x, y)) newGame();
      else if (inBtn(MENU[1], x, y)) { goScreen(SC_ROOM); ask("", J_ROOM); startMove(MOVE(MV_THINK)); }
      else if (inBtn(MENU[2], x, y)) { showReaction(F_DANCE, 4500); startMove(MOVE(MV_DANCE)); say(PICK(L_DANCE)); }
      else if (inBtn(MENU[3], x, y)) { showReaction(F_TALK, 15000); startMove(MOVE(MV_WAVE)); ask(PICK(TALK_PROMPTS), J_ASK); }
      break;
    case SC_GAME:
      if (xoResult) {
        if (inBtn(BTN_AGAIN, x, y)) newGame();
        else if (inBtn(BTN_MENU, x, y)) goScreen(SC_MENU);
      } else if (!robotTurn && x >= GX && x < GX + CELL * 3 && y >= GY && y < GY + CELL * 3) {
        int i = ((y - GY) / CELL) * 3 + (x - GX) / CELL;
        if (!board[i]) {
          board[i] = 1;
          checkGameEnd();
          if (!xoResult) { robotTurn = true; robotMoveAt = millis() + 700 + random(600); if (random(4) == 0) say(PICK(L_MYTURN)); }
        }
      }
      break;
    case SC_ROOM: case SC_SHOW:
      goScreen(SC_EYES);
      break;
  }
}

// ================= setup / loop =================
void setup() {
  Serial.begin(115200);
  pinMode(PIN_LCD_BL, OUTPUT); digitalWrite(PIN_LCD_BL, LOW);
  gfx->begin(); gfx->fillScreen(COL_BG); gfx->flush();
  Wire.begin(PIN_TP_SDA, PIN_TP_SCL);
  randomSeed(esp_random());

  if (USE_SPEAKER) {
    spk.setPins(PIN_SPK_BCLK, PIN_SPK_LRC, PIN_SPK_DIN);
    if (!spk.begin(I2S_MODE_STD, TTS_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO)) Serial.println("[SPK] I2S failed");
  }
  if (USE_SERVO) for (int i = 0; i < 6; i++) {
    bool ok = ledcAttach(SERVO_PIN[i], 50, 14);
    Serial.printf("[SERVO] %d GPIO %2d : %s\n", i, SERVO_PIN[i], ok ? "OK" : "FAILED");
    writeServo(i, 0);
  }
  if (USE_WIFI) {
    WiFi.mode(WIFI_STA); WiFi.setAutoReconnect(true); startWifi();
    configTzTime("ICT-7", "pool.ntp.org", "time.google.com");
  }
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 2, nullptr, 0);
}

void loop() {
  ensureWifi();
  uint32_t now = millis();

  // ทักทายครั้งแรกเมื่อต่อเน็ตได้
  static bool greeted = false;
  if (!greeted && online() && now > 3000) { greeted = true; say(PICK(L_GREET)); startMove(MOVE(MV_WAVE)); }

  // การแตะ: แตะสั้น = กด, กดค้าง 1 วิ ที่หน้าตา = จั๊กจี้
  static bool wasDown = false, longDone = false;
  static uint32_t downAt = 0;
  static uint32_t lastSeen = 0;
  int16_t x, y;
  bool down = readTouch(x, y);
  if (down) lastSeen = now;
  bool held = down || (now - lastSeen < 80);               // กันสัญญาณหลุดชั่วขณะ
  if (held && !wasDown) { downAt = now; longDone = false; if (down) onTap(x, y); }
  if (held && !longDone && now - downAt > 1000 && (screen == SC_EYES || screen == SC_SHOW) && showFace != F_LAUGH) {
    longDone = true; showReaction(F_LAUGH, 2500); startMove(MOVE(MV_HAPPY)); say(PICK(L_TICKLE));
  }
  wasDown = held;

  // หุ่นเดินเกม
  if (screen == SC_GAME && robotTurn && !xoResult && now > robotMoveAt) {
    int m = robotChoose();
    if (m >= 0) board[m] = 2;
    robotTurn = false;
    checkGameEnd();
  }

  // กลับหน้าตาเองเมื่อหมดเวลา
  if (screen == SC_SHOW && now > showUntil && !jobBusy && !speaking && !curMove) goScreen(SC_EYES);
  if (screen == SC_MENU && now - screenAt > 12000) goScreen(SC_EYES);
  if (screen == SC_ROOM && now - screenAt > 25000 && !jobBusy) goScreen(SC_EYES);

  updateServos();
  static uint32_t lastFrame = 0;
  if (now - lastFrame >= 40) { lastFrame = now; render(); }
}
