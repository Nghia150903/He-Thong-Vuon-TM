/*
 * ĐỒ ÁN TỐT NGHIỆP: HỆ THỐNG VƯỜN THÔNG MINH DÙNG ESP32
 * Tính năng:
 *   1. Lọc nhiễu số đa tầng: Moving Average O(1) cho ADC + Kalman 1D cho siêu âm HC-SR04
 *   2. Web Server đa trang (Multi-Tab SPA): Điều khiển | Biểu đồ | Hẹn giờ | Dự đoán & Cảnh báo
 *   3. Chế độ Hẹn giờ thiết bị (4 lịch chạy độc lập, lưu Flash NVS)
 *   4. Báo cáo phân tích & tổng kết ngày tự động gửi Telegram (Cài giờ / Bật-Tắt trên Web)
 *   5. Nhật ký hoạt động thiết bị (Event Log) + Xuất Excel/CSV + AI Function Calling
 *   6. Hiển thị Dashboard tĩnh trực quan trên LCD I2C 20x4 (không chuyển trang)
 */
#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <DHT.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <time.h>

// ======================= 1. CẤU HÌNH WIFI & NTP =======================
const char* WIFI_SSID = "iqoo";
const char* WIFI_PASS = "11111111";
const char* NTP_SERVER = "pool.ntp.org";
const long  GMT_OFFSET = 7 * 3600; // Múi giờ Việt Nam GMT+7
const int   DST_OFFSET = 0;

// ======================= 1B. MẬT KHẨU WEB, TELEGRAM, AI =======================
const char* WEB_USER = "admin";
const char* WEB_PASS = "123123";
const char* BOT_TOKEN = "9009223823:AAFPFHe6h3UlDF89ah2e9iu0c4iNimHhlyU";
const long long OWNER_IDS[]  = {6620565823LL};
const long long VIEWER_IDS[] = {0};
const char* AI_API_KEY = "AQ.Ab8RN6IjzXVJWRG2BKi8c2YbraIFFtiuwtcAikJaRvjfRTXyiQ";
const char* AI_MODEL   = "gemini-flash-lite-latest";

// ======================= 2. KHAI BÁO CHÂN =======================
#define PIN_DHT      4
#define PIN_SOIL     34    // ADC1_CH6
#define PIN_LDR      35    // ADC1_CH7
#define PIN_TRIG     5
#define PIN_ECHO     18
#define PIN_BUZZER   23

// 4 relay: [0]=Bơm 1, [1]=Đèn LED, [2]=Quạt, [3]=Bơm 2
const int RELAY_PIN[4] = {25, 26, 27, 33};
const char* RELAY_NAMES[4] = {"Bơm 1", "Đèn LED", "Quạt", "Bơm 2"};
#define RELAY_ON     HIGH
#define RELAY_OFF    LOW

#define DHT_TYPE     DHT22
#define LCD_ADDR     0x27
#define LCD_COLS     20
#define LCD_ROWS     4

// ======================= 3. HIỆU CHỈNH CẢM BIẾN =======================
const int SOIL_DRY = 3200;
const int SOIL_WET = 1400;
const bool SOIL_RESISTIVE = true;
const bool LDR_DIGITAL    = false;
const bool LDR_INVERT     = true;

// ======================= 4. NGƯỠNG TỰ ĐỘNG =======================
float soilOn    = 40;
float lightOn   = 30;
float tempOn    = 32;
float humOn     = 85;
float emptyCm   = 15;
float fullCm    = 5;

// ======================= 5. BỘ LỌC SỐ (MOVING AVERAGE & KALMAN 1D) =======================
struct MovingAverage {
  static const int N = 5;
  float buf[N] = {0};
  int idx = 0, count = 0;
  float sum = 0;
  float update(float newVal) {
    sum -= buf[idx];
    buf[idx] = newVal;
    sum += newVal;
    idx = (idx + 1) % N;
    if (count < N) count++;
    return sum / count;
  }
};

// Bộ lọc Kalman 1 chiều (1D Kalman Filter) tối ưu chống nhiễu gai cho cảm biến siêu âm
struct KalmanFilter {
  float Q; // Nhiễu quá trình (độ biến thiên thực tế của mực nước)
  float R; // Nhiễu đo lường (độ nhiễu sóng siêu âm HC-SR04)
  float x; // Giá trị ước lượng hiện tại
  float P; // Sai số ước lượng
  bool initialized;
  KalmanFilter(float q = 0.05f, float r = 2.5f)
    : Q(q), R(r), x(0), P(1.0f), initialized(false) {}
  float update(float measurement) {
    if (!initialized) {
      x = measurement;
      initialized = true;
      return x;
    }
    // 1. Bước dự đoán (Predict)
    P = P + Q;
    // 2. Bước cập nhật (Update)
    float K = P / (P + R); // Hệ số khuếch đại Kalman (Kalman Gain)
    x = x + K * (measurement - x);
    P = (1.0f - K) * P;
    return x;
  }
};

MovingAverage soilFilter;
MovingAverage lightFilter;
KalmanFilter  distKalman(0.05f, 2.5f);

struct TgMsg { long long chatId; char* body; };
struct TgCmd { long long chatId; char text[48]; };

DHT dht(PIN_DHT, DHT_TYPE);
LiquidCrystal_I2C lcd(LCD_ADDR, LCD_COLS, LCD_ROWS);
WebServer server(80);
Preferences prefs;

void tgBroadcast(const char* plain);
void tgReply(long long chatId, const char* plain);
void tgHandleCommand(const TgCmd& c);
void sendDailySummaryReport();

float temp = 0, hum = 0;
int soilRaw = 0, soilPct = 0, lightPct = 0;
bool soilFault = false;
float distanceCm = 0;
enum WaterState { W_MID = 0, W_EMPTY = 1, W_FULL = 2 };
WaterState waterState = W_MID;
bool pump2Latch = false;
bool autoMode = true;
bool relayState[4] = {false, false, false, false};
bool lastWrittenRelay[4] = {false, false, false, false};
unsigned long lastDht = 0, lastFastSensor = 0, lastLcd = 0, lastWifi = 0, lastSchedCheck = 0;
bool wifiWasUp = false;

// --- Thống kê tích lũy trong ngày ---
struct DailyStats {
  int dayOfYear;
  unsigned long samples;
  float tMin, tMax, tSum;
  float hMin, hMax, hSum;
  int sMin, sMax; long sSum;
  int lMin, lMax; long lSum;
  int pump1Count, lightCount, fanCount, pump2Count;
} dStats = {-1, 0, 999, -999, 0, 999, -999, 0, 999, -999, 0, 999, -999, 0, 0, 0, 0, 0};

// Cài đặt gửi báo cáo tổng kết ngày qua Telegram
bool reportEn     = true;
int  reportHour   = 20;
int  reportMinute = 0;
int  reportSentDay = -1;
volatile bool triggerReportNow = false;

void resetDailyStats(int yday) {
  dStats.dayOfYear = yday;
  dStats.samples = 0;
  dStats.tMin = 999;  dStats.tMax = -999; dStats.tSum = 0;
  dStats.hMin = 999;  dStats.hMax = -999; dStats.hSum = 0;
  dStats.sMin = 999;  dStats.sMax = -999; dStats.sSum = 0;
  dStats.lMin = 999;  dStats.lMax = -999; dStats.lSum = 0;
  dStats.pump1Count = 0; dStats.lightCount = 0;
  dStats.fanCount = 0;   dStats.pump2Count = 0;
}

void updateDailyStats() {
  struct tm ti;
  int yday = getLocalTime(&ti, 5) ? ti.tm_yday : 0;
  if (dStats.dayOfYear != yday) resetDailyStats(yday);
  if (temp > 0) {
    if (temp < dStats.tMin) dStats.tMin = temp;
    if (temp > dStats.tMax) dStats.tMax = temp;
    dStats.tSum += temp;
  }
  if (hum > 0) {
    if (hum < dStats.hMin) dStats.hMin = hum;
    if (hum > dStats.hMax) dStats.hMax = hum;
    dStats.hSum += hum;
  }
  if (!soilFault) {
    if (soilPct < dStats.sMin) dStats.sMin = soilPct;
    if (soilPct > dStats.sMax) dStats.sMax = soilPct;
    dStats.sSum += soilPct;
  }
  if (lightPct < dStats.lMin) dStats.lMin = lightPct;
  if (lightPct > dStats.lMax) dStats.lMax = lightPct;
  dStats.lSum += lightPct;
  dStats.samples++;
}

String getNowStr(bool withDate = false) {
  struct tm ti;
  if (!getLocalTime(&ti, 10)) {
    unsigned long s = millis() / 1000;
    char b[16];
    snprintf(b, sizeof(b), "%02lu:%02lu:%02lu", (s / 3600) % 24, (s / 60) % 60, s % 60);
    return String(b);
  }
  char buf[24];
  if (withDate) strftime(buf, sizeof(buf), "%d/%m %H:%M:%S", &ti);
  else          strftime(buf, sizeof(buf), "%H:%M:%S", &ti);
  return String(buf);
}

// --- Lưu lịch sử 60 điểm dữ liệu trên RAM ---
#define HIST_MAX 60
struct HistPoint {
  float t;
  float h;
  int soil;
  int light;
  char ts[10];
};
HistPoint hist[HIST_MAX];
int histCount = 0;
int histHead = 0;
unsigned long lastHist = 0;
const unsigned long HIST_INTERVAL = 10000;

void addHistory() {
  hist[histHead].t = temp;
  hist[histHead].h = hum;
  hist[histHead].soil = soilFault ? 0 : soilPct;
  hist[histHead].light = lightPct;
  String nowS = getNowStr(false);
  strncpy(hist[histHead].ts, nowS.c_str(), 9);
  hist[histHead].ts[9] = 0;
  histHead = (histHead + 1) % HIST_MAX;
  if (histCount < HIST_MAX) histCount++;
  updateDailyStats();
}

// --- Nhật ký bật/tắt thiết bị (Event Log) ---
#define LOG_MAX 25
struct EventLog {
  char timeStr[18];
  char msg[64];
};
EventLog logs[LOG_MAX];
int logCount = 0;
int logHead = 0;

void addEventLog(const char* text) {
  String ts = getNowStr(true);
  strncpy(logs[logHead].timeStr, ts.c_str(), 17);
  logs[logHead].timeStr[17] = 0;
  strncpy(logs[logHead].msg, text, 63);
  logs[logHead].msg[63] = 0;
  logHead = (logHead + 1) % LOG_MAX;
  if (logCount < LOG_MAX) logCount++;
}

// --- Chế độ Hẹn giờ (4 lịch chạy độc lập) ---
#define SCHED_MAX 4
struct ScheduleItem {
  bool en;
  int dev;
  int hour;
  int minute;
  int durSec;
  int lastDay;
};
ScheduleItem scheds[SCHED_MAX] = {
  {false, 0, 6,  30, 30, -1},
  {false, 0, 17, 30, 30, -1},
  {false, 1, 18, 0,  3600, -1},
  {false, 2, 12, 0,  600, -1}
};
unsigned long schedOffAt[4] = {0, 0, 0, 0};

// --- Còi kêu không chặn chương trình ---
int beepLeft = 0;
unsigned long beepOnMs = 0, beepOffMs = 0, beepLast = 0;
bool beepOn = false;

// ======================= 6. GIAO DIỆN WEB ĐA TRANG (MULTI-TAB SPA) =======================
const char PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="vi">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Vườn Thông Minh ESP32</title>
<style>
  :root {
    --primary: #217339;
    --primary-dark: #175429;
    --bg: #eef3ee;
    --card: #ffffff;
    --text: #1e293b;
    --muted: #64748b;
    --border: #e2e8f0;
  }
  * { box-sizing: border-box; }
  body { font-family: 'Segoe UI', Arial, sans-serif; margin: 0; background: var(--bg); color: var(--text); }
  
  /* Header & Sticky Navbar */
  header { background: linear-gradient(135deg, #2e7d32, #1b5e20); color: #fff; padding: 14px 12px 10px; text-align: center; }
  header h1 { margin: 0; font-size: 20px; letter-spacing: 0.5px; }
  header small { display: block; font-size: 12.5px; margin-top: 4px; opacity: 0.92; }
  nav {
    display: flex; justify-content: center; background: var(--primary-dark);
    position: sticky; top: 0; z-index: 100; box-shadow: 0 2px 8px rgba(0,0,0,0.18);
    overflow-x: auto;
  }
  nav button {
    background: transparent; border: none; color: #cbd5e1; padding: 12px 16px;
    font-size: 13.5px; font-weight: 600; cursor: pointer; border-bottom: 3px solid transparent;
    border-radius: 0; margin: 0; white-space: nowrap; transition: all 0.2s;
  }
  nav button:hover { color: #fff; background: rgba(255,255,255,0.08); }
  nav button.active { color: #fff; border-bottom: 3px solid #6ee7b7; background: rgba(255,255,255,0.12); }

  /* Layout & Tab Transitions */
  .wrap { max-width: 1000px; margin: 16px auto; padding: 0 12px 28px; }
  .tab-page { display: none; animation: fadeIn 0.22s ease; }
  .tab-page.active { display: block; }
  @keyframes fadeIn { from { opacity: 0; transform: translateY(4px); } to { opacity: 1; transform: translateY(0); } }
  h3 { margin: 16px 0 10px; font-size: 16px; color: #1e293b; display: flex; justify-content: space-between; align-items: center; flex-wrap: wrap; gap: 8px; }
  .grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(148px, 1fr)); gap: 10px; }
  .grid-2 { display: grid; grid-template-columns: repeat(auto-fit, minmax(300px, 1fr)); gap: 12px; }
  .cgrid { display: grid; grid-template-columns: repeat(auto-fit, minmax(320px, 1fr)); gap: 12px; }
  .card { background: var(--card); border-radius: 12px; padding: 14px; text-align: center; box-shadow: 0 2px 6px rgba(0,0,0,0.05); margin-bottom: 12px; border: 1px solid rgba(0,0,0,0.04); }
  .card span.lbl { font-size: 12.5px; color: var(--muted); display: block; }
  .card b.val { display: block; font-size: 22px; margin-top: 6px; color: #0f172a; }
  .ctitle { font-size: 14px; font-weight: 700; margin-bottom: 8px; display: flex; justify-content: space-between; }

  /* Buttons & Inputs */
  .btn { padding: 9px 15px; border: 0; border-radius: 8px; font-size: 13.5px; font-weight: 600; cursor: pointer; background: #94a3b8; color: #fff; margin: 3px; transition: 0.15s; }
  .btn:hover:not(:disabled) { filter: brightness(1.06); }
  .btn.on { background: #2e7d32; }
  .btn.off { background: #c62828; }
  .btn.blue { background: #1565c0; }
  .btn:disabled { opacity: 0.45; cursor: not-allowed; }
  input, select { padding: 7px 8px; margin: 3px; border: 1px solid #cbd5e1; border-radius: 6px; font-size: 13.5px; }
  input[type=number] { width: 68px; }
  canvas { width: 100%; height: 180px; display: block; }

  /* Tables & Badges */
  table { width: 100%; border-collapse: collapse; font-size: 13px; text-align: left; }
  th, td { padding: 8px 10px; border-bottom: 1px solid var(--border); }
  th { background: #f8fafc; color: var(--primary); font-weight: 700; }
  .logbox { max-height: 270px; overflow-y: auto; text-align: left; }
  .badge { display: inline-block; padding: 3px 9px; border-radius: 99px; font-size: 12px; font-weight: 700; }
  .b-ok { background: #dcfce7; color: #166534; }
  .b-warn { background: #fef3c7; color: #92400e; }
  .b-err { background: #fee2e2; color: #991b1b; }

  /* Alert & AI Prediction Boxes */
  .alert-item { text-align: left; padding: 12px 14px; border-radius: 9px; margin-bottom: 10px; border-left: 4px solid #cbd5e1; background: #f8fafc; font-size: 13.5px; line-height: 1.45; }
  .alert-item.ok { background: #f0fdf4; border-left-color: #22c55e; color: #14532d; }
  .alert-item.warn { background: #fffbeb; border-left-color: #f59e0b; color: #78350f; }
  .alert-item.danger { background: #fef2f2; border-left-color: #ef4444; color: #7f1d1d; }
  .cfg-row { display: flex; justify-content: space-between; align-items: center; padding: 6px 0; border-bottom: 1px dashed #e2e8f0; }
  .cfg-row:last-child { border-bottom: none; }
</style>
</head>
<body>
<header>
  <h1>🌱 HỆ THỐNG VƯỜN THÔNG MINH</h1>
  <small id="clk">Đang đồng bộ giờ hệ thống (NTP)...</small>
</header>
<nav>
  <button class="tab-btn active" onclick="openTab('tab-ctrl', this)">🎛️ Giám sát & Điều khiển</button>
  <button class="tab-btn" onclick="openTab('tab-data', this)">📈 Dữ liệu & Biểu đồ</button>
  <button class="tab-btn" onclick="openTab('tab-sched', this)">⏰ Ngưỡng & Hẹn giờ</button>
  <button class="tab-btn" onclick="openTab('tab-ai', this)">🤖 Dự đoán & Cảnh báo</button>
</nav>
<div class="wrap">
  <!-- ==================== TRANG 1: GIÁM SÁT & ĐIỀU KHIỂN ==================== -->
  <div id="tab-ctrl" class="tab-page active">
    <h3>
      <span>Thông số môi trường (Lọc Moving Average & Kalman 1D)</span>
      <span id="topAlertBadge" class="badge b-ok">Hệ thống ổn định</span>
    </h3>
    <div class="grid">
      <div class="card"><span class="lbl">🌡️ Nhiệt độ</span><b class="val" id="temp">--</b></div>
      <div class="card"><span class="lbl">💧 Độ ẩm không khí</span><b class="val" id="hum">--</b></div>
      <div class="card"><span class="lbl">🌱 Độ ẩm đất</span><b class="val" id="soil">--</b></div>
      <div class="card"><span class="lbl">☀️ Ánh sáng</span><b class="val" id="light">--</b></div>
      <div class="card"><span class="lbl">📏 Khoảng cách (Kalman)</span><b class="val" id="dist">--</b></div>
      <div class="card"><span class="lbl">🚰 Mực nước bồn</span><b class="val" id="water">--</b></div>
    </div>
    <h3>Chế độ vận hành: <span id="mode" style="color:#2e7d32">--</span></h3>
    <div class="card" style="display:flex; justify-content:space-between; align-items:center; flex-wrap:wrap; gap:10px; text-align:left;">
      <div>
        <b>Chuyển đổi phương thức điều khiển:</b><br>
        <span style="font-size:12.5px; color:#64748b;">Chế độ Tự động tự vận hành theo ngưỡng cảm biến kể cả khi mất mạng.</span>
      </div>
      <div>
        <button class="btn" id="bAuto" onclick="setMode(1)">🤖 TỰ ĐỘNG</button>
        <button class="btn" id="bMan" onclick="setMode(0)">🖐️ THỦ CÔNG</button>
      </div>
    </div>
    <h3>Bảng điều khiển 04 thiết bị chấp hành</h3>
    <div class="grid">
      <div class="card"><span class="lbl">🚿 Bơm 1 (Tưới cây)</span><button class="btn" id="r0" onclick="tg(0)" style="margin-top:8px;width:100%">--</button></div>
      <div class="card"><span class="lbl">💡 Đèn LED quang hợp</span><button class="btn" id="r1" onclick="tg(1)" style="margin-top:8px;width:100%">--</button></div>
      <div class="card"><span class="lbl">🌀 Quạt thông gió</span><button class="btn" id="r2" onclick="tg(2)" style="margin-top:8px;width:100%">--</button></div>
      <div class="card"><span class="lbl">⛽ Bơm 2 (Cấp nước bồn)</span><button class="btn" id="r3" onclick="tg(3)" style="margin-top:8px;width:100%">--</button></div>
    </div>
  </div>

  <!-- ==================== TRANG 2: DỮ LIỆU CẢM BIẾN & BIỂU ĐỒ ==================== -->
  <div id="tab-data" class="tab-page">
    <h3>
      <span>Biểu đồ lịch sử 4 thông số (60 điểm gần nhất)</span>
      <button class="btn blue" onclick="location.href='/export'">⬇ Xuất Excel (CSV)</button>
    </h3>
    <div class="cgrid">
      <div class="card">
        <div class="ctitle" style="color:#e53935"><span>🌡️ Nhiệt độ (°C)</span><span id="vt">--</span></div>
        <canvas id="c_temp"></canvas>
      </div>
      <div class="card">
        <div class="ctitle" style="color:#1e88e5"><span>💧 Độ ẩm không khí (%)</span><span id="vh">--</span></div>
        <canvas id="c_hum"></canvas>
      </div>
      <div class="card">
        <div class="ctitle" style="color:#2e7d32"><span>🌱 Độ ẩm đất (%)</span><span id="vs">--</span></div>
        <canvas id="c_soil"></canvas>
      </div>
      <div class="card">
        <div class="ctitle" style="color:#ef6c00"><span>☀️ Ánh sáng (%)</span><span id="vl">--</span></div>
        <canvas id="c_light"></canvas>
      </div>
    </div>
    <h3>Thống kê nhanh trên tập dữ liệu biểu đồ</h3>
    <div class="card" style="overflow-x:auto">
      <table>
        <thead><tr><th>Thông số</th><th>Giá trị hiện tại</th><th>Thấp nhất (Min)</th><th>Trung bình (Avg)</th><th>Cao nhất (Max)</th></tr></thead>
        <tbody id="statTable"><tr><td colspan="5">Đang tải dữ liệu thống kê...</td></tr></tbody>
      </table>
    </div>
  </div>

  <!-- ==================== TRANG 3: NGƯỠNG TỰ ĐỘNG & HẸN GIỜ ==================== -->
  <div id="tab-sched" class="tab-page">
    <div class="grid-2">
      <div>
        <h3>Cài đặt ngưỡng tự động (Hysteresis)</h3>
        <div class="card" style="text-align:left">
          <div class="cfg-row"><span>Bật Bơm 1 khi độ ẩm đất &lt;</span><div><input id="cs" type="number"> %</div></div>
          <div class="cfg-row"><span>Bật Đèn khi ánh sáng &lt;</span><div><input id="cl" type="number"> %</div></div>
          <div class="cfg-row"><span>Bật Quạt khi nhiệt độ &gt;</span><div><input id="ct" type="number"> °C</div></div>
          <div class="cfg-row"><span>Hoặc độ ẩm KK &gt; (100=tắt)</span><div><input id="ch" type="number"> %</div></div>
          <div class="cfg-row"><span>Cạn nước khi khoảng cách ≥</span><div><input id="ce" type="number"> cm</div></div>
          <div class="cfg-row"><span>Đầy nước khi khoảng cách ≤</span><div><input id="cf" type="number"> cm</div></div>
          <button class="btn on" onclick="save()" style="margin-top:12px;width:100%">💾 LƯU NGƯỠNG VÀO FLASH</button>
        </div>
      </div>
      <div>
        <h3>Lập lịch hẹn giờ tự động (Giờ NTP)</h3>
        <div class="card" style="text-align:left;overflow-x:auto">
          <table>
            <tr><th>Bật</th><th>Thiết bị</th><th>Giờ : Phút</th><th>Chạy (giây)</th></tr>
            <tr><td><input type="checkbox" id="se0"></td><td><select id="sd0"><option value="0">Bơm 1</option><option value="1">Đèn LED</option><option value="2">Quạt</option><option value="3">Bơm 2</option></select></td><td><input type="number" id="sh0" min="0" max="23"> : <input type="number" id="sm0" min="0" max="59"></td><td><input type="number" id="st0" min="1" max="86400"></td></tr>
            <tr><td><input type="checkbox" id="se1"></td><td><select id="sd1"><option value="0">Bơm 1</option><option value="1">Đèn LED</option><option value="2">Quạt</option><option value="3">Bơm 2</option></select></td><td><input type="number" id="sh1" min="0" max="23"> : <input type="number" id="sm1" min="0" max="59"></td><td><input type="number" id="st1" min="1" max="86400"></td></tr>
            <tr><td><input type="checkbox" id="se2"></td><td><select id="sd2"><option value="0">Bơm 1</option><option value="1">Đèn LED</option><option value="2">Quạt</option><option value="3">Bơm 2</option></select></td><td><input type="number" id="sh2" min="0" max="23"> : <input type="number" id="sm2" min="0" max="59"></td><td><input type="number" id="st2" min="1" max="86400"></td></tr>
            <tr><td><input type="checkbox" id="se3"></td><td><select id="sd3"><option value="0">Bơm 1</option><option value="1">Đèn LED</option><option value="2">Quạt</option><option value="3">Bơm 2</option></select></td><td><input type="number" id="sh3" min="0" max="23"> : <input type="number" id="sm3" min="0" max="59"></td><td><input type="number" id="st3" min="1" max="86400"></td></tr>
          </table>
          <button class="btn on" onclick="saveSched()" style="margin-top:12px;width:100%">⏰ LƯU LỊCH HẸN GIỜ</button>
        </div>
      </div>
    </div>
  </div>

  <!-- ==================== TRANG 4: DỰ ĐOÁN, TRỢ LÝ AI & CẢNH BÁO ==================== -->
  <div id="tab-ai" class="tab-page">
    <h3>Chẩn đoán & Dự đoán rủi ro vi khí hậu tức thời</h3>
    <div class="card" style="text-align:left">
      <div id="predList">Đang phân tích dữ liệu cảm biến...</div>
    </div>
    <h3>Báo cáo phân tích chuyên sâu & Tổng kết ngày (Gemini AI + Telegram)</h3>
    <div class="card" style="text-align:left">
      <label><input type="checkbox" id="ren"> <b>Tự động gửi tổng kết số liệu & phân tích khuyến nghị AI mỗi ngày qua Telegram</b></label><br><br>
      Giờ gửi tự động hằng ngày: <input type="number" id="rh" min="0" max="23"> : <input type="number" id="rm" min="0" max="59">
      <div style="margin-top:10px">
        <button class="btn on" onclick="saveReport()">💾 LƯU CÀI ĐẶT BÁO CÁO</button>
        <button class="btn blue" onclick="testReport()">📨 PHÂN TÍCH AI & GỬI TELEGRAM NGAY</button>
      </div>
    </div>
    <h3>Nhật ký cảnh báo & Hoạt động thiết bị (25 sự kiện gần nhất)</h3>
    <div class="card logbox">
      <table><thead><tr><th style="width:145px">Thời gian</th><th>Nội dung sự kiện / Cảnh báo</th></tr></thead><tbody id="logs"></tbody></table>
    </div>
  </div>
</div>

<script>
function g(i){return document.getElementById(i)}
let st=null, histCache=[], first=true;
function openTab(tabId, btn){
  document.querySelectorAll('.tab-page').forEach(p=>p.classList.remove('active'));
  document.querySelectorAll('.tab-btn').forEach(b=>b.classList.remove('active'));
  g(tabId).classList.add('active');
  if(btn) btn.classList.add('active');
  localStorage.setItem('garden_active_tab', tabId);
  if(tabId==='tab-data') renderAllCharts();
}
function drawSingleChart(canvasId, h, key, color, fillRgba, minV, maxV){
  const c=g(canvasId);
  if(!c || c.clientWidth===0) return;
  const dpr=window.devicePixelRatio||1;
  const w=c.clientWidth, ht=c.clientHeight;
  c.width=w*dpr; c.height=ht*dpr;
  const ctx=c.getContext('2d'); ctx.scale(dpr,dpr);
  const padL=36, padR=12, padT=10, padB=20;
  const gw=w-padL-padR, gh=ht-padT-padB;
  ctx.clearRect(0,0,w,ht);
  ctx.strokeStyle='#ececec'; ctx.fillStyle='#777'; ctx.font='11px Arial';
  for(let i=0;i<=4;i++){
    let val=minV+(maxV-minV)*(i/4);
    let y=padT+gh-(i/4)*gh;
    ctx.beginPath(); ctx.moveTo(padL,y); ctx.lineTo(w-padR,y); ctx.stroke();
    ctx.fillText(Math.round(val),4,y+4);
  }
  if(!h || h.length<2){
    ctx.fillText('Đang thu thập dữ liệu...', padL+16, padT+gh/2);
    return;
  }
  ctx.beginPath();
  h.forEach((pt,idx)=>{
    let x=padL+(idx/(h.length-1))*gw;
    let v=Math.max(minV,Math.min(maxV,pt[key]));
    let y=padT+gh-((v-minV)/(maxV-minV))*gh;
    if(idx===0){ ctx.moveTo(x,padT+gh); ctx.lineTo(x,y); }
    else ctx.lineTo(x,y);
  });
  ctx.lineTo(padL+gw, padT+gh);
  ctx.closePath();
  ctx.fillStyle=fillRgba;
  ctx.fill();
  ctx.strokeStyle=color; ctx.lineWidth=2.2; ctx.beginPath();
  h.forEach((pt,idx)=>{
    let x=padL+(idx/(h.length-1))*gw;
    let v=Math.max(minV,Math.min(maxV,pt[key]));
    let y=padT+gh-((v-minV)/(maxV-minV))*gh;
    if(idx===0) ctx.moveTo(x,y); else ctx.lineTo(x,y);
  });
  ctx.stroke();
  let last=h[h.length-1];
  let lx=padL+gw, lv=Math.max(minV,Math.min(maxV,last[key]));
  let ly=padT+gh-((lv-minV)/(maxV-minV))*gh;
  ctx.fillStyle=color; ctx.beginPath(); ctx.arc(lx,ly,3.5,0,Math.PI*2); ctx.fill();
  ctx.fillStyle='#666';
  ctx.fillText(h[0].ts, padL, ht-4);
  ctx.fillText(last.ts, w-padR-ctx.measureText(last.ts).width, ht-4);
}
function renderAllCharts(){
  drawSingleChart('c_temp',  histCache, 't', '#e53935', 'rgba(229,57,53,0.12)',  0, 50);
  drawSingleChart('c_hum',   histCache, 'h', '#1e88e5', 'rgba(30,136,229,0.12)', 0, 100);
  drawSingleChart('c_soil',  histCache, 's', '#2e7d32', 'rgba(46,125,50,0.14)',  0, 100);
  drawSingleChart('c_light', histCache, 'l', '#ef6c00', 'rgba(239,108,0,0.12)',  0, 100);
}
function updateStatsAndPredictions(){
  if(!st) return;
  let alerts = [];
  let warnCount = 0;
  if(st.soilErr){
    alerts.push('<div class="alert-item danger"><b>🚨 Lỗi phần cứng cảm biến độ ẩm đất:</b> Tín hiệu đầu dò bị đứt hoặc hở mạch. Hệ thống đã tự động khóa Bơm 1 để chống tưới tràn.</div>');
    warnCount++;
  } else if(st.soil < st.cfg.soil){
    alerts.push('<div class="alert-item warn"><b>🌱 Dự đoán thiếu ẩm cục bộ:</b> Độ ẩm đất ('+st.soil+'%) đang thấp hơn ngưỡng ('+st.cfg.soil+'%). Cần tưới bổ sung để tránh héo rễ.</div>');
    warnCount++;
  }
  if(st.water === 1){
    alerts.push('<div class="alert-item danger"><b>🚰 Cảnh báo bồn chứa CẠN NƯỚC:</b> Mực nước đã chạm ngưỡng cạn ('+st.dist+' cm ≥ '+st.cfg.empty+' cm). '+(st.auto?'Bơm 2 đang cấp bù nước.':'Hãy bật Bơm 2 để cấp nước!')+'</div>');
    warnCount++;
  } else if(st.water === 2){
    alerts.push('<div class="alert-item ok"><b>✅ Bồn nước ĐẦY:</b> Khóa bảo vệ chống tràn đã kích hoạt, ngăn tuyệt đối Bơm 2 chạy quá mức.</div>');
  }
  if(st.temp > st.cfg.temp){
    alerts.push('<div class="alert-item warn"><b>🌡️ Cảnh báo nhiệt độ cao ('+st.temp+' °C):</b> Vượt ngưỡng '+st.cfg.temp+' °C, nguy cơ thoát hơi nước nhanh. Quạt thông gió được ưu tiên làm mát.</div>');
    warnCount++;
  }
  if(st.light < st.cfg.light){
    alerts.push('<div class="alert-item warn"><b>☀️ Thiếu bức xạ ánh sáng ('+st.light+'%):</b> Cường độ sáng thấp hơn ngưỡng '+st.cfg.light+'%, cần bổ sung đèn quang hợp.</div>');
  }
  if(histCache.length >= 4){
    let dT = (histCache[histCache.length-1].t - histCache[0].t).toFixed(1);
    let dS = histCache[histCache.length-1].s - histCache[0].s;
    alerts.push('<div class="alert-item ok"><b>📊 Phân tích xu hướng ngắn hạn:</b> Từ '+histCache[0].ts+' đến '+histCache[histCache.length-1].ts+', nhiệt độ biến thiên '+(dT>=0?'+':'')+dT+' °C và độ ẩm đất thay đổi '+(dS>=0?'+':'')+dS+'%.</div>');
  }
  if(alerts.length === 0){
    alerts.push('<div class="alert-item ok"><b>🌿 Vi khí hậu lý tưởng:</b> Tất cả thông số nhiệt độ, độ ẩm đất, ánh sáng và mực nước đều nằm trong vùng an toàn.</div>');
  }
  g('predList').innerHTML = alerts.join('');
  const badge = g('topAlertBadge');
  if(warnCount > 0){
    badge.className = 'badge b-warn';
    badge.innerText = '⚠️ Có ' + warnCount + ' cảnh báo cần lưu ý';
  } else {
    badge.className = 'badge b-ok';
    badge.innerText = '✅ Hệ thống ổn định';
  }
  if(histCache.length > 0){
    const calc = (k, unit, dec) => {
      let arr = histCache.map(x=>x[k]);
      let mn = Math.min(...arr).toFixed(dec), mx = Math.max(...arr).toFixed(dec);
      let av = (arr.reduce((a,b)=>a+b,0)/arr.length).toFixed(dec);
      return {mn: mn+unit, av: av+unit, mx: mx+unit};
    };
    let sT = calc('t',' °C',1), sH = calc('h',' %',0), sS = calc('s',' %',0), sL = calc('l',' %',0);
    g('statTable').innerHTML =
      '<tr><td><b>🌡️ Nhiệt độ</b></td><td>'+st.temp+' °C</td><td>'+sT.mn+'</td><td>'+sT.av+'</td><td>'+sT.mx+'</td></tr>'+
      '<tr><td><b>💧 Độ ẩm không khí</b></td><td>'+st.hum+' %</td><td>'+sH.mn+'</td><td>'+sH.av+'</td><td>'+sH.mx+'</td></tr>'+
      '<tr><td><b>🌱 Độ ẩm đất</b></td><td>'+(st.soilErr?'LỖI':st.soil+' %')+'</td><td>'+sS.mn+'</td><td>'+sS.av+'</td><td>'+sS.mx+'</td></tr>'+
      '<tr><td><b>☀️ Ánh sáng</b></td><td>'+st.light+' %</td><td>'+sL.mn+'</td><td>'+sL.av+'</td><td>'+sL.mx+'</td></tr>';
  }
}
async function load(){
 try{
  const d=await(await fetch('/data')).json(); st=d;
  g('clk').innerText='Giờ hệ thống (NTP): '+d.now;
  g('temp').innerText=d.temp+' °C'; g('hum').innerText=d.hum+' %';
  g('soil').innerText=d.soilErr?'LỖI CẢM BIẾN':d.soil+' %';
  g('soil').style.color=d.soilErr?'#dc2626':'#0f172a';
  g('light').innerText=d.light+' %';
  g('dist').innerText=d.dist+' cm';
  const wEl = g('water');
  wEl.innerText=['Bình thường','CẠN NƯỚC','ĐẦY NƯỚC'][d.water];
  wEl.style.color = d.water===1 ? '#dc2626' : (d.water===2 ? '#1565c0' : '#16a34a');
  g('vt').innerText=d.temp+' °C'; g('vh').innerText=d.hum+' %';
  g('vs').innerText=d.soil+' %'; g('vl').innerText=d.light+' %';
  g('mode').innerText=d.auto?'TỰ ĐỘNG':'THỦ CÔNG';
  g('bAuto').className=d.auto?'btn on':'btn'; g('bMan').className=d.auto?'btn':'btn on';
  for(let i=0;i<4;i++){
   const b=g('r'+i); b.innerText=d.relay[i]?'ĐANG BẬT':'ĐANG TẮT';
   b.className=d.relay[i]?'btn on':'btn off'; b.disabled=!!d.auto;
  }
  if(first){
   g('cs').value=d.cfg.soil;g('cl').value=d.cfg.light;g('ct').value=d.cfg.temp;g('ch').value=d.cfg.hum;
   g('ce').value=d.cfg.empty;g('cf').value=d.cfg.full;
   g('ren').checked=!!d.rep.en; g('rh').value=d.rep.h; g('rm').value=d.rep.m;
   d.sched.forEach((s,i)=>{g('se'+i).checked=!!s.en;g('sd'+i).value=s.dev;g('sh'+i).value=s.h;g('sm'+i).value=s.m;g('st'+i).value=s.dur;});
   first=false;
  }
  updateStatsAndPredictions();
 }catch(e){}
}
async function loadHistLogs(){
 try{
  histCache=await(await fetch('/history')).json();
  renderAllCharts();
  updateStatsAndPredictions();
  const lg=await(await fetch('/logs')).json();
  g('logs').innerHTML=lg.map(x=>'<tr><td>'+x.t+'</td><td>'+x.m+'</td></tr>').join('');
 }catch(e){}
}
function setMode(a){fetch('/mode?m='+(a?'auto':'manual')).then(()=>{load();loadHistLogs();})}
function tg(i){if(!st||st.auto)return;fetch('/relay?id='+(i+1)+'&s='+(st.relay[i]?0:1)).then(()=>{load();loadHistLogs();})}
function save(){fetch('/set?soil='+g('cs').value+'&light='+g('cl').value+'&temp='+g('ct').value+'&hum='+g('ch').value+
 '&empty='+g('ce').value+'&full='+g('cf').value).then(()=>alert('Đã lưu ngưỡng vào bộ nhớ Flash!'))}
function saveSched(){
 let q=[];
 for(let i=0;i<4;i++) q.push('e'+i+'='+(g('se'+i).checked?1:0)+'&d'+i+'='+g('sd'+i).value+'&h'+i+'='+g('sh'+i).value+'&m'+i+'='+g('sm'+i).value+'&t'+i+'='+g('st'+i).value);
 fetch('/sched?'+q.join('&')).then(()=>alert('Đã lưu lịch hẹn giờ!'));
}
function saveReport(){
 fetch('/report_cfg?en='+(g('ren').checked?1:0)+'&h='+g('rh').value+'&m='+g('rm').value).then(()=>alert('Đã lưu cài đặt báo cáo ngày!'));
}
function testReport(){
 fetch('/report_now').then(()=>{alert('Đang tổng hợp dữ liệu và gửi phân tích AI qua Telegram!');loadHistLogs();});
}
window.addEventListener('DOMContentLoaded', ()=>{
  const saved = localStorage.getItem('garden_active_tab');
  if(saved && g(saved)){
    const btn = Array.from(document.querySelectorAll('.tab-btn')).find(b=>b.getAttribute('onclick').includes(saved));
    openTab(saved, btn);
  }
});
window.addEventListener('resize', renderAllCharts);
setInterval(load,2000); load();
setInterval(loadHistLogs,6000); loadHistLogs();
</script>
</body>
</html>
)rawliteral";

// ======================= 7. HÀM CÒI =======================
void startBeep(int times, int onMs, int offMs) {
  beepLeft = times; beepOnMs = onMs; beepOffMs = offMs;
  beepOn = true; beepLast = millis();
  digitalWrite(PIN_BUZZER, HIGH);
}

void handleBeep() {
  if (beepLeft <= 0) return;
  unsigned long now = millis();
  if (beepOn && now - beepLast >= beepOnMs) {
    digitalWrite(PIN_BUZZER, LOW);
    beepOn = false; beepLast = now; beepLeft--;
  } else if (!beepOn && now - beepLast >= beepOffMs) {
    digitalWrite(PIN_BUZZER, HIGH);
    beepOn = true; beepLast = now;
  }
}

// ======================= 8. ĐỌC CẢM BIẾN & LỌC NHIỄU =======================
float readRawDistanceCm() {
  digitalWrite(PIN_TRIG, LOW);  delayMicroseconds(2);
  digitalWrite(PIN_TRIG, HIGH); delayMicroseconds(10);
  digitalWrite(PIN_TRIG, LOW);
  long d = pulseIn(PIN_ECHO, HIGH, 30000);
  if (d <= 0) return -1;
  float cm = d * 0.0343 / 2.0;
  return (cm > 400.0) ? -1 : cm;
}

void readSlowDhtSensor() {
  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (isnan(t) || isnan(h)) return;
  temp = t;
  hum = h;
}

void readFastSensors() {
  int rawSoilNow = analogRead(PIN_SOIL);
  soilFault = SOIL_RESISTIVE ? (rawSoilNow < 30) : (rawSoilNow < 200 || rawSoilNow > 3900);
  float smoothSoilRaw = soilFilter.update((float)rawSoilNow);
  soilRaw = (int)smoothSoilRaw;
  soilPct = constrain(map(soilRaw, SOIL_DRY, SOIL_WET, 0, 100), 0, 100);

  int rawLightPct = 0;
  if (LDR_DIGITAL) {
    rawLightPct = digitalRead(PIN_LDR) ? 0 : 100;
  } else {
    int ldrRaw = analogRead(PIN_LDR);
    rawLightPct = constrain(map(ldrRaw, 0, 4095, 0, 100), 0, 100);
  }
  if (LDR_INVERT) rawLightPct = 100 - rawLightPct;
  lightPct = (int)(lightFilter.update((float)rawLightPct) + 0.5f);

  float rawDist = readRawDistanceCm();
  if (rawDist > 0) {
    distanceCm = distKalman.update(rawDist);
  }
}

// ======================= 9. LOGIC ĐIỀU KHIỂN & HẸN GIỜ =======================
void updateWater() {
  if (distanceCm <= 0) return;
  const float H = 1.5;
  WaterState ns = waterState;
  if (waterState == W_FULL) {
    if (distanceCm > fullCm + H) ns = (distanceCm >= emptyCm) ? W_EMPTY : W_MID;
  } else if (waterState == W_EMPTY) {
    if (distanceCm < emptyCm - H) ns = (distanceCm <= fullCm) ? W_FULL : W_MID;
  } else {
    if (distanceCm >= emptyCm)     ns = W_EMPTY;
    else if (distanceCm <= fullCm) ns = W_FULL;
  }

  static WaterState pending = W_MID;
  static unsigned long pendingSince = 0;
  if (ns == waterState) { pending = waterState; return; }
  if (ns != pending) { pending = ns; pendingSince = millis(); return; }

  unsigned long need = (ns == W_FULL) ? 1500UL : 6000UL;
  if (millis() - pendingSince < need) return;

  static unsigned long lastBeepAt = 0;
  bool canBeep = (lastBeepAt == 0) || (millis() - lastBeepAt > 30000UL);
  if (ns == W_EMPTY) {
    if (canBeep) { startBeep(3, 300, 200); lastBeepAt = millis(); }
    tgBroadcast(autoMode ? "⚠️ [Vườn Thông Minh] Bồn nước đã CẠN, đang bật Bơm 2 cấp nước"
                         : "⚠️ [Vườn Thông Minh] Bồn nước đã CẠN (chế độ thủ công nên Bơm 2 không tự bật)");
    addEventLog("Cảnh báo: Bồn nước CẠN");
    pump2Latch = true;
  } else if (ns == W_FULL) {
    if (canBeep) { startBeep(2, 800, 200); lastBeepAt = millis(); }
    tgBroadcast("✅ [Vườn Thông Minh] Bồn nước đã ĐẦY, đã tắt Bơm 2");
    addEventLog("Bồn nước ĐẦY - Ngắt Bơm 2");
    pump2Latch = false;
  }
  waterState = ns;
}

void writeOutputs(const char* source = "Hệ thống") {
  if (waterState == W_FULL) {
    relayState[3] = false;
    schedOffAt[3] = 0;
  }
  for (int i = 0; i < 4; i++) {
    digitalWrite(RELAY_PIN[i], relayState[i] ? RELAY_ON : RELAY_OFF);
    if (relayState[i] != lastWrittenRelay[i]) {
      lastWrittenRelay[i] = relayState[i];
      if (relayState[i]) {
        if (i == 0) dStats.pump1Count++;
        if (i == 1) dStats.lightCount++;
        if (i == 2) dStats.fanCount++;
        if (i == 3) dStats.pump2Count++;
      }
      char msg[64];
      snprintf(msg, sizeof(msg), "%s: %s (%s)", RELAY_NAMES[i], relayState[i] ? "BẬT" : "TẮT", source);
      addEventLog(msg);
    }
  }
}

void checkSchedules() {
  unsigned long nowMs = millis();
  bool changed = false;
  for (int i = 0; i < 4; i++) {
    if (schedOffAt[i] != 0 && (long)(nowMs - schedOffAt[i]) >= 0) {
      schedOffAt[i] = 0;
      relayState[i] = false;
      if (i == 3) pump2Latch = false;
      changed = true;
    }
  }

  struct tm ti;
  if (getLocalTime(&ti, 5)) {
    for (int s = 0; s < SCHED_MAX; s++) {
      if (!scheds[s].en) continue;
      if (ti.tm_hour == scheds[s].hour && ti.tm_min == scheds[s].minute && ti.tm_yday != scheds[s].lastDay) {
        scheds[s].lastDay = ti.tm_yday;
        int d = scheds[s].dev;
        if (d >= 0 && d < 4) {
          if (d == 0 && soilFault) continue;
          if (d == 3 && waterState == W_FULL) continue;
          relayState[d] = true;
          if (d == 3) pump2Latch = true;
          schedOffAt[d] = nowMs + (unsigned long)scheds[s].durSec * 1000UL;
          changed = true;
          char tgMsg[110];
          snprintf(tgMsg, sizeof(tgMsg), "⏰ [Vườn Thông Minh] Hẹn giờ bật %s trong %d giây", RELAY_NAMES[d], scheds[s].durSec);
          tgBroadcast(tgMsg);
        }
      }
    }
    if (reportEn && ti.tm_hour == reportHour && ti.tm_min == reportMinute && ti.tm_yday != reportSentDay) {
      reportSentDay = ti.tm_yday;
      triggerReportNow = true;
    }
  }
  if (changed) writeOutputs("Hẹn giờ");
}

void runAuto() {
  if (!autoMode) return;
  if (schedOffAt[0] == 0) {
    if (soilFault) relayState[0] = false;
    else if (soilPct < soilOn) relayState[0] = true;
    else if (soilPct > fminf(soilOn + 20, 100)) relayState[0] = false;
  }
  if (schedOffAt[1] == 0) {
    if (lightPct < lightOn) relayState[1] = true;
    else if (lightPct > fminf(lightOn + 20, 100)) relayState[1] = false;
  }
  if (schedOffAt[2] == 0) {
    if (temp > tempOn || hum > humOn) relayState[2] = true;
    else if (temp < tempOn - 2 && hum < humOn - 5) relayState[2] = false;
  }
  if (schedOffAt[3] == 0) {
    if (waterState == W_EMPTY)     pump2Latch = true;
    else if (waterState == W_FULL) pump2Latch = false;
    relayState[3] = pump2Latch;
  }
}

// ======================= 10. LCD 20x4 (DASHBOARD TĨNH) =======================
void lcdLine(int row, const char* text) {
  char buf[LCD_COLS + 1];
  snprintf(buf, sizeof(buf), "%-20s", text); // Căn lề trái 20 ký tự, tự xóa ký tự thừa
  lcd.setCursor(0, row);
  lcd.print(buf);
}

void updateLcd() {
  char l0[24], l1[24], l2[24], l3[24];

  // Dòng 0: Nhiệt độ | Độ ẩm không khí | Chế độ hoạt động (20 ký tự)
  snprintf(l0, sizeof(l0), "T:%4.1fC H:%3.0f%%  %s",
           temp, hum, autoMode ? "AUTO" : "MAN ");

  // Dòng 1: Độ ẩm đất | Ánh sáng | Trạng thái bồn nước (20 ký tự)
  const char* wStr = (waterState == W_EMPTY) ? "CAN" : (waterState == W_FULL) ? "DAY" : "OK ";
  if (soilFault) {
    snprintf(l1, sizeof(l1), "Dat:LOI AS:%3d%% B:%s", lightPct, wStr);
  } else {
    snprintf(l1, sizeof(l1), "Dat:%2d%% AS:%3d%% B:%s", soilPct, lightPct, wStr);
  }

  // Dòng 2: Trạng thái 4 thiết bị (1 = BẬT, 0 = TẮT) (20 ký tự)
  snprintf(l2, sizeof(l2), "B1:%d DEN:%d Q:%d  B2:%d",
           relayState[0] ? 1 : 0,
           relayState[1] ? 1 : 0,
           relayState[2] ? 1 : 0,
           relayState[3] ? 1 : 0);

  // Dòng 3: Địa chỉ IP Web Server & Giờ hệ thống NTP (20 ký tự)
  struct tm ti;
  char hm[6] = "--:--";
  if (getLocalTime(&ti, 5)) {
    snprintf(hm, sizeof(hm), "%02d:%02d", ti.tm_hour, ti.tm_min);
  }
  String ipStr = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : "Mat WiFi";
  snprintf(l3, sizeof(l3), "%-15s%s", ipStr.c_str(), hm);

  lcdLine(0, l0);
  lcdLine(1, l1);
  lcdLine(2, l2);
  lcdLine(3, l3);
}

// ======================= 11. LƯU TRỮ FLASH & WEB SERVER =======================
void loadSettings() {
  prefs.begin("vuon", false);
  soilOn  = prefs.getFloat("soil",  soilOn);
  lightOn = prefs.getFloat("light", lightOn);
  tempOn  = prefs.getFloat("temp",  tempOn);
  humOn   = prefs.getFloat("hum",   humOn);
  emptyCm = prefs.getFloat("empty", emptyCm);
  fullCm  = prefs.getFloat("full",  fullCm);
  reportEn     = prefs.getBool("repen", reportEn);
  reportHour   = prefs.getInt("reph",   reportHour);
  reportMinute = prefs.getInt("repm",   reportMinute);
  for (int i = 0; i < SCHED_MAX; i++) {
    String p = "sc" + String(i);
    scheds[i].en     = prefs.getBool((p + "e").c_str(), scheds[i].en);
    scheds[i].dev    = prefs.getInt((p + "d").c_str(), scheds[i].dev);
    scheds[i].hour   = prefs.getInt((p + "h").c_str(), scheds[i].hour);
    scheds[i].minute = prefs.getInt((p + "m").c_str(), scheds[i].minute);
    scheds[i].durSec = prefs.getInt((p + "t").c_str(), scheds[i].durSec);
  }
  prefs.end();
}

void saveSettings() {
  prefs.begin("vuon", false);
  prefs.putFloat("soil",  soilOn);
  prefs.putFloat("light", lightOn);
  prefs.putFloat("temp",  tempOn);
  prefs.putFloat("hum",   humOn);
  prefs.putFloat("empty", emptyCm);
  prefs.putFloat("full",  fullCm);
  prefs.end();
}

void saveReportSettings() {
  prefs.begin("vuon", false);
  prefs.putBool("repen", reportEn);
  prefs.putInt("reph",   reportHour);
  prefs.putInt("repm",   reportMinute);
  prefs.end();
}

void saveSchedules() {
  prefs.begin("vuon", false);
  for (int i = 0; i < SCHED_MAX; i++) {
    String p = "sc" + String(i);
    prefs.putBool((p + "e").c_str(), scheds[i].en);
    prefs.putInt((p + "d").c_str(), scheds[i].dev);
    prefs.putInt((p + "h").c_str(), scheds[i].hour);
    prefs.putInt((p + "m").c_str(), scheds[i].minute);
    prefs.putInt((p + "t").c_str(), scheds[i].durSec);
  }
  prefs.end();
}

String buildJson() {
  String s = "{";
  s += "\"now\":\"" + getNowStr(true) + "\",";
  s += "\"temp\":" + String(temp, 1) + ",";
  s += "\"hum\":" + String(hum, 1) + ",";
  s += "\"soil\":" + String(soilPct) + ",";
  s += "\"soilErr\":" + String(soilFault ? 1 : 0) + ",";
  s += "\"light\":" + String(lightPct) + ",";
  s += "\"dist\":" + String(distanceCm, 1) + ",";
  s += "\"water\":" + String((int)waterState) + ",";
  s += "\"auto\":" + String(autoMode ? 1 : 0) + ",";
  s += "\"relay\":[";
  for (int i = 0; i < 4; i++) { s += String(relayState[i] ? 1 : 0); if (i < 3) s += ","; }
  s += "],\"cfg\":{";
  s += "\"soil\":" + String(soilOn, 0) + ",";
  s += "\"light\":" + String(lightOn, 0) + ",";
  s += "\"temp\":" + String(tempOn, 0) + ",";
  s += "\"hum\":" + String(humOn, 0) + ",";
  s += "\"empty\":" + String(emptyCm, 0) + ",";
  s += "\"full\":" + String(fullCm, 0) + "},\"rep\":{";
  s += "\"en\":" + String(reportEn ? 1 : 0) + ",";
  s += "\"h\":" + String(reportHour) + ",";
  s += "\"m\":" + String(reportMinute) + "},\"sched\":[";
  for (int i = 0; i < SCHED_MAX; i++) {
    s += "{\"en\":" + String(scheds[i].en ? 1 : 0) +
         ",\"dev\":" + String(scheds[i].dev) +
         ",\"h\":" + String(scheds[i].hour) +
         ",\"m\":" + String(scheds[i].minute) +
         ",\"dur\":" + String(scheds[i].durSec) + "}";
    if (i < SCHED_MAX - 1) s += ",";
  }
  s += "]}";
  return s;
}

String buildHistoryJson() {
  String s = "[";
  int start = (histCount == HIST_MAX) ? histHead : 0;
  for (int i = 0; i < histCount; i++) {
    int idx = (start + i) % HIST_MAX;
    s += "{\"t\":" + String(hist[idx].t, 1) +
         ",\"h\":" + String(hist[idx].h, 0) +
         ",\"s\":" + String(hist[idx].soil) +
         ",\"l\":" + String(hist[idx].light) +
         ",\"ts\":\"" + String(hist[idx].ts) + "\"}";
    if (i < histCount - 1) s += ",";
  }
  s += "]";
  return s;
}

String buildLogsJson() {
  String s = "[";
  for (int i = 0; i < logCount; i++) {
    int idx = (logHead - 1 - i + LOG_MAX) % LOG_MAX;
    s += "{\"t\":\"" + String(logs[idx].timeStr) + "\",\"m\":\"" + String(logs[idx].msg) + "\"}";
    if (i < logCount - 1) s += ",";
  }
  s += "]";
  return s;
}

String buildCsvReport() {
  String csv = "\xEF\xBB\xBF";
  csv += "BAO CAO DU LIEU LICH SU CAM BIEN - VUON THONG MINH\n";
  csv += "Thoi gian,Nhiet do (C),Do am KK (%),Do am dat (%),Anh sang (%)\n";
  int start = (histCount == HIST_MAX) ? histHead : 0;
  for (int i = 0; i < histCount; i++) {
    int idx = (start + i) % HIST_MAX;
    csv += String(hist[idx].ts) + "," + String(hist[idx].t, 1) + "," +
           String(hist[idx].h, 0) + "," + String(hist[idx].soil) + "," +
           String(hist[idx].light) + "\n";
  }
  csv += "\nNHAT KY HOAT DONG THIET BI\n";
  csv += "Thoi gian,Su kien\n";
  for (int i = 0; i < logCount; i++) {
    int idx = (logHead - 1 - i + LOG_MAX) % LOG_MAX;
    csv += String(logs[idx].timeStr) + ",\"" + String(logs[idx].msg) + "\"\n";
  }
  return csv;
}

bool checkAuth() {
  if (server.authenticate(WEB_USER, WEB_PASS)) return true;
  server.requestAuthentication(BASIC_AUTH, "Vuon Thong Minh");
  return false;
}

void setupServer() {
  server.on("/", []() { if (!checkAuth()) return; server.send_P(200, "text/html; charset=utf-8", PAGE); });
  server.on("/data", []() { if (!checkAuth()) return; server.send(200, "application/json", buildJson()); });
  server.on("/history", []() { if (!checkAuth()) return; server.send(200, "application/json", buildHistoryJson()); });
  server.on("/logs", []() { if (!checkAuth()) return; server.send(200, "application/json", buildLogsJson()); });
  server.on("/export", []() {
    if (!checkAuth()) return;
    server.sendHeader("Content-Disposition", "attachment; filename=\"bao_cao_vuon_thong_minh.csv\"");
    server.send(200, "text/csv; charset=utf-8", buildCsvReport());
  });
  server.on("/mode", []() {
    if (!checkAuth()) return;
    bool newMode = (server.arg("m") == "auto");
    if (newMode != autoMode) {
      autoMode = newMode;
      addEventLog(autoMode ? "Chuyển sang chế độ TỰ ĐỘNG (Web)" : "Chuyển sang chế độ THỦ CÔNG (Web)");
    }
    runAuto();
    writeOutputs("Tự động");
    server.send(200, "text/plain", "OK");
  });
  server.on("/relay", []() {
    if (!checkAuth()) return;
    if (autoMode) { server.send(403, "text/plain", "Dang o che do TU DONG"); return; }
    int id = server.arg("id").toInt() - 1;
    bool on = server.arg("s").toInt() == 1;
    if (id >= 0 && id < 4) {
      schedOffAt[id] = 0;
      relayState[id] = on;
      if (id == 3) pump2Latch = on;
      writeOutputs("Thủ công Web");
    }
    server.send(200, "text/plain", "OK");
  });
  server.on("/set", []() {
    if (!checkAuth()) return;
    if (server.hasArg("soil"))  soilOn  = constrain(server.arg("soil").toFloat(), 0, 80);
    if (server.hasArg("light")) lightOn = constrain(server.arg("light").toFloat(), 0, 80);
    if (server.hasArg("temp"))  tempOn  = constrain(server.arg("temp").toFloat(), 10, 60);
    if (server.hasArg("hum"))   humOn   = constrain(server.arg("hum").toFloat(), 30, 100);
    if (server.hasArg("empty")) emptyCm = constrain(server.arg("empty").toFloat(), 3, 400);
    if (server.hasArg("full"))  fullCm  = constrain(server.arg("full").toFloat(), 2, 400);
    saveSettings();
    addEventLog("Cập nhật ngưỡng tự động (Web)");
    server.send(200, "text/plain", "OK");
  });
  server.on("/sched", []() {
    if (!checkAuth()) return;
    for (int i = 0; i < SCHED_MAX; i++) {
      String si = String(i);
      if (server.hasArg("e" + si)) scheds[i].en     = (server.arg("e" + si).toInt() == 1);
      if (server.hasArg("d" + si)) scheds[i].dev    = constrain(server.arg("d" + si).toInt(), 0, 3);
      if (server.hasArg("h" + si)) scheds[i].hour   = constrain(server.arg("h" + si).toInt(), 0, 23);
      if (server.hasArg("m" + si)) scheds[i].minute = constrain(server.arg("m" + si).toInt(), 0, 59);
      if (server.hasArg("t" + si)) scheds[i].durSec = constrain(server.arg("t" + si).toInt(), 1, 86400);
      scheds[i].lastDay = -1;
    }
    saveSchedules();
    addEventLog("Cập nhật lịch hẹn giờ (Web)");
    server.send(200, "text/plain", "OK");
  });
  server.on("/report_cfg", []() {
    if (!checkAuth()) return;
    if (server.hasArg("en")) reportEn     = (server.arg("en").toInt() == 1);
    if (server.hasArg("h"))  reportHour   = constrain(server.arg("h").toInt(), 0, 23);
    if (server.hasArg("m"))  reportMinute = constrain(server.arg("m").toInt(), 0, 59);
    reportSentDay = -1;
    saveReportSettings();
    addEventLog(reportEn ? "Bật báo cáo tổng kết ngày (Web)" : "Tắt báo cáo tổng kết ngày (Web)");
    server.send(200, "text/plain", "OK");
  });
  server.on("/report_now", []() {
    if (!checkAuth()) return;
    triggerReportNow = true;
    addEventLog("Yêu cầu gửi báo cáo phân tích ngay (Web)");
    server.send(200, "text/plain", "OK");
  });
  server.begin();
}

// ======================= 13. TELEGRAM + GEMINI AI + BÁO CÁO TỔNG KẾT NGÀY =======================
QueueHandle_t tgOutQ = NULL;
QueueHandle_t tgCmdQ = NULL;
long tgOffset = 0;
bool tgFirstPoll = true;
unsigned long aiLastAt = 0;

String jsonEscape(const char* s) {
  String o;
  o.reserve(strlen(s) + 16);
  for (; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (c == '"')       o += "\\\"";
    else if (c == '\\') o += "\\\\";
    else if (c == '\n') o += "\\n";
    else if (c < 0x20)  { }
    else                o += (char)c;
  }
  return o;
}

bool jsonGetString(const String& src, const char* key, int from, int to, String& out) {
  String pat = String("\"") + key + "\"";
  int i = src.indexOf(pat, from);
  if (i < 0 || (to >= 0 && i >= to)) return false;
  i += pat.length();
  int n = src.length();
  while (i < n && (src[i] == ' ' || src[i] == ':' || src[i] == '\n' || src[i] == '\r' || src[i] == '\t')) i++;
  if (i >= n || src[i] != '"') return false;
  i++;
  out = "";
  while (i < n) {
    char c = src[i];
    if (c == '\\' && i + 1 < n) { out += c; out += src[i + 1]; i += 2; continue; }
    if (c == '"') return true;
    out += c;
    i++;
  }
  return false;
}

bool jsonGetLong(const String& src, const char* pat, int from, int to, long long& out) {
  int i = src.indexOf(pat, from);
  if (i < 0 || (to >= 0 && i >= to)) return false;
  out = strtoll(src.c_str() + i + strlen(pat), NULL, 10);
  return true;
}

bool inList(const long long* a, size_t n, long long id) {
  if (id == 0) return false;
  for (size_t i = 0; i < n; i++) if (a[i] == id) return true;
  return false;
}
bool isOwner(long long id)  { return inList(OWNER_IDS,  sizeof(OWNER_IDS)  / sizeof(long long), id); }
bool isViewer(long long id) { return inList(VIEWER_IDS, sizeof(VIEWER_IDS) / sizeof(long long), id); }

void tgPushRaw(long long chatId, const String& escaped) {
  if (!tgOutQ) return;
  TgMsg m;
  m.chatId = chatId;
  m.body = strdup(escaped.c_str());
  if (!m.body) return;
  if (xQueueSend(tgOutQ, &m, 0) != pdTRUE) free(m.body);
}
void tgBroadcast(const char* plain)                { tgPushRaw(0, jsonEscape(plain)); }
void tgReply(long long chatId, const char* plain)  { tgPushRaw(chatId, jsonEscape(plain)); }

int tgRequest(const String& url, const String* body, String& resp, int timeoutMs,
              const char* hdrName = NULL, const char* hdrVal = NULL) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  if (!http.begin(client, url)) return -100;
  http.setTimeout(timeoutMs);
  if (hdrName) http.addHeader(hdrName, hdrVal);
  int code;
  if (body) { http.addHeader("Content-Type", "application/json"); code = http.POST(*body); }
  else      { code = http.GET(); }
  resp = (code > 0) ? http.getString() : String("");
  http.end();
  return code;
}

void tgSendOne(long long chatId, const char* escaped) {
  char idBuf[24];
  snprintf(idBuf, sizeof(idBuf), "%lld", chatId);
  String url  = String("https://api.telegram.org/bot") + BOT_TOKEN + "/sendMessage";
  String body = String("{\"chat_id\":") + idBuf + ",\"text\":\"" + escaped + "\"}";
  String resp;
  tgRequest(url, &body, resp, 10000);
}

void tgSendAll(const char* escaped) {
  for (size_t i = 0; i < sizeof(OWNER_IDS) / sizeof(long long); i++)
    if (OWNER_IDS[i] != 0) tgSendOne(OWNER_IDS[i], escaped);
  for (size_t i = 0; i < sizeof(VIEWER_IDS) / sizeof(long long); i++)
    if (VIEWER_IDS[i] != 0) tgSendOne(VIEWER_IDS[i], escaped);
}

void sendDailySummaryReport() {
  unsigned long n = (dStats.samples > 0) ? dStats.samples : 1;
  float tAvg = (dStats.samples > 0) ? (dStats.tSum / n) : temp;
  float hAvg = (dStats.samples > 0) ? (dStats.hSum / n) : hum;
  int   sAvg = (dStats.samples > 0) ? (dStats.sSum / n) : soilPct;
  int   lAvg = (dStats.samples > 0) ? (dStats.lSum / n) : lightPct;
  float tMin = (dStats.tMin < 900) ? dStats.tMin : temp;
  float tMax = (dStats.tMax > -900) ? dStats.tMax : temp;
  float hMin = (dStats.hMin < 900) ? dStats.hMin : hum;
  float hMax = (dStats.hMax > -900) ? dStats.hMax : hum;
  int   sMin = (dStats.sMin < 900) ? dStats.sMin : soilPct;
  int   sMax = (dStats.sMax > -900) ? dStats.sMax : soilPct;
  int   lMin = (dStats.lMin < 900) ? dStats.lMin : lightPct;
  int   lMax = (dStats.lMax > -900) ? dStats.lMax : lightPct;

  char summary[750];
  snprintf(summary, sizeof(summary),
    "📊 BÁO CÁO TỔNG KẾT NGÀY - VƯỜN THÔNG MINH\n"
    "Thời điểm: %s\n"
    "• Nhiệt độ: TB %.1f°C (Thấp %.1f°C - Cao %.1f°C)\n"
    "• Độ ẩm KK: TB %.0f%% (Thấp %.0f%% - Cao %.0f%%)\n"
    "• Độ ẩm đất: TB %d%% (Thấp %d%% - Cao %d%%)\n"
    "• Ánh sáng: TB %d%% (Thấp %d%% - Cao %d%%)\n"
    "• Hoạt động thiết bị: Bơm 1 bật %d lần | Đèn %d lần | Quạt %d lần | Bơm 2 bật %d lần.",
    getNowStr(true).c_str(), tAvg, tMin, tMax, hAvg, hMin, hMax,
    sAvg, sMin, sMax, lAvg, lMin, lMax,
    dStats.pump1Count, dStats.lightCount, dStats.fanCount, dStats.pump2Count);

  String aiNote = "";
  if (strncmp(AI_API_KEY, "DAN_", 4) != 0 && strlen(AI_API_KEY) >= 20) {
    String prompt = String("Dựa vào số liệu tổng kết trong ngày của hệ thống Vườn Thông Minh dưới đây, "
                           "hãy viết nhận xét đánh giá vi khí hậu và đưa ra 2 khuyến nghị chăm sóc/chỉnh ngưỡng ngắn gọn (dưới 90 từ, tiếng Việt, không dùng markdown):\n") + summary;
    String body = String("{\"contents\":[{\"parts\":[{\"text\":\"") + jsonEscape(prompt.c_str()) +
                  "\"}]}],\"generationConfig\":{\"maxOutputTokens\":512}}";
    String url = String("https://generativelanguage.googleapis.com/v1beta/models/") + AI_MODEL + ":generateContent";
    String resp;
    if (tgRequest(url, &body, resp, 20000, "x-goog-api-key", AI_API_KEY) == 200) {
      String rawAns;
      if (jsonGetString(resp, "text", 0, -1, rawAns) && rawAns.length() > 0) {
        aiNote = String("\\n\\n🤖 PHÂN TÍCH & KHUYẾN NGHỊ TỪ AI:\\n") + rawAns;
      }
    }
  }
  String fullEscaped = jsonEscape(summary) + aiNote;
  tgSendAll(fullEscaped.c_str());
}

String tgStatusText() {
  const char* wtxt = (waterState == W_EMPTY) ? "CẠN" : (waterState == W_FULL) ? "ĐẦY" : "bình thường";
  char soilS[24];
  if (soilFault) snprintf(soilS, sizeof(soilS), "LỖI CẢM BIẾN");
  else           snprintf(soilS, sizeof(soilS), "%d %%", soilPct);
  char buf[650];
  snprintf(buf, sizeof(buf),
    "🌱 VƯỜN THÔNG MINH (%s)\n"
    "Nhiệt độ: %.1f °C | Độ ẩm KK: %.0f %%\n"
    "Độ ẩm đất: %s | Ánh sáng: %d %%\n"
    "Mực nước: %.1f cm (%s)\n"
    "Chế độ: %s\n"
    "Bơm 1: %s | Đèn: %s | Quạt: %s | Bơm 2: %s",
    getNowStr(false).c_str(), temp, hum, soilS, lightPct, distanceCm, wtxt,
    autoMode ? "TỰ ĐỘNG" : "THỦ CÔNG",
    relayState[0] ? "BẬT" : "TẮT", relayState[1] ? "BẬT" : "TẮT",
    relayState[2] ? "BẬT" : "TẮT", relayState[3] ? "BẬT" : "TẮT");
  return String(buf);
}

void tgHandleCommand(const TgCmd& c) {
  bool owner = isOwner(c.chatId);
  String cmd = c.text;
  if (cmd == "/start" || cmd == "/help") {
    if (owner)
      tgReply(c.chatId,
        "📋 VƯỜN THÔNG MINH - LỆNH & TRỢ LÝ AI\n"
        "/status - xem số liệu hiện tại\n"
        "/report - tổng kết & phân tích ngày ngay\n"
        "/auto - chế độ tự động\n"
        "/manual - chế độ thủ công\n"
        "/bom1_on  /bom1_off | /den_on  /den_off\n"
        "/quat_on  /quat_off | /bom2_on  /bom2_off\n"
        "💡 Nhắn tiếng Việt tự nhiên cho AI để phân tích hoặc điều khiển thiết bị.");
    else
      tgReply(c.chatId, "Bạn có quyền xem. Gõ /status để xem số liệu Vườn Thông Minh.");
    return;
  }
  if (cmd == "/status") { tgReply(c.chatId, tgStatusText().c_str()); return; }
  if (!owner) { tgReply(c.chatId, "Bạn chỉ có quyền xem. Gõ /status."); return; }
  if (cmd == "/report") {
    tgReply(c.chatId, "⏳ Đang tổng hợp số liệu và phân tích báo cáo ngày...");
    triggerReportNow = true;
    return;
  }
  if (cmd == "/auto" || cmd == "/manual") {
    autoMode = (cmd == "/auto");
    addEventLog(autoMode ? "Chế độ TỰ ĐỘNG (Telegram)" : "Chế độ THỦ CÔNG (Telegram)");
    runAuto();
    writeOutputs("Tự động");
    tgReply(c.chatId, autoMode ? "✅ Đã chuyển sang chế độ TỰ ĐỘNG" : "✅ Đã chuyển sang chế độ THỦ CÔNG");
    return;
  }
  int idx = -1; bool on = false;
  if      (cmd == "/bom1_on")  { idx = 0; on = true; }
  else if (cmd == "/bom1_off") { idx = 0; on = false; }
  else if (cmd == "/den_on")   { idx = 1; on = true; }
  else if (cmd == "/den_off")  { idx = 1; on = false; }
  else if (cmd == "/quat_on")  { idx = 2; on = true; }
  else if (cmd == "/quat_off") { idx = 2; on = false; }
  else if (cmd == "/bom2_on")  { idx = 3; on = true; }
  else if (cmd == "/bom2_off") { idx = 3; on = false; }
  if (idx < 0) { tgReply(c.chatId, "Lệnh không hợp lệ. Gõ /help."); return; }
  if (autoMode) { tgReply(c.chatId, "⚠️ Đang ở chế độ TỰ ĐỘNG. Hãy gõ /manual trước."); return; }
  relayState[idx] = on;
  if (idx == 3) pump2Latch = on;
  writeOutputs("Telegram");
  char buf[96];
  snprintf(buf, sizeof(buf), "✅ %s: %s", RELAY_NAMES[idx], relayState[idx] ? "BẬT" : "TẮT");
  tgReply(c.chatId, buf);
}

void tgProcessCommands() {
  if (!tgCmdQ) return;
  TgCmd c;
  while (xQueueReceive(tgCmdQ, &c, 0) == pdTRUE) tgHandleCommand(c);
}

String executeAiTool(const String& fnName, const String& resp, int argsPos) {
  if (fnName == "set_mode") {
    String m;
    jsonGetString(resp, "mode", argsPos, -1, m);
    autoMode = (m == "auto");
    addEventLog(autoMode ? "Chế độ TỰ ĐỘNG (AI)" : "Chế độ THỦ CÔNG (AI)");
    runAuto();
    writeOutputs("AI");
    return autoMode ? "Đã chuyển Vườn Thông Minh sang chế độ TỰ ĐỘNG." : "Đã chuyển Vườn Thông Minh sang chế độ THỦ CÔNG.";
  }
  if (fnName == "control_device") {
    long long dev = -1;
    jsonGetLong(resp, "\"device\":", argsPos, -1, dev);
    int stIdx = resp.indexOf("\"state\":", argsPos);
    bool on = (stIdx > 0 && resp.indexOf("true", stIdx) > 0 && resp.indexOf("true", stIdx) < stIdx + 20);
    if (dev < 0 || dev > 3) return "Lỗi: Mã thiết bị không hợp lệ (0-3).";
    if (autoMode) {
      autoMode = false;
      addEventLog("AI tự chuyển THỦ CÔNG để điều khiển");
    }
    if (dev == 3 && on && waterState == W_FULL) {
      return "Không thể bật Bơm 2 vì bồn nước đang ĐẦY.";
    }
    schedOffAt[dev] = 0;
    relayState[dev] = on;
    if (dev == 3) pump2Latch = on;
    writeOutputs("Trợ lý AI");
    char b[96];
    snprintf(b, sizeof(b), "Đã %s %s thành công.", on ? "BẬT" : "TẮT", RELAY_NAMES[dev]);
    return String(b);
  }
  if (fnName == "set_schedule") {
    long long slot = 0, dev = 0, h = 6, m = 0, dur = 30;
    jsonGetLong(resp, "\"slot\":", argsPos, -1, slot);
    jsonGetLong(resp, "\"device\":", argsPos, -1, dev);
    jsonGetLong(resp, "\"hour\":", argsPos, -1, h);
    jsonGetLong(resp, "\"minute\":", argsPos, -1, m);
    jsonGetLong(resp, "\"duration\":", argsPos, -1, dur);
    int idx = constrain((int)slot, 0, SCHED_MAX - 1);
    scheds[idx].en     = true;
    scheds[idx].dev    = constrain((int)dev, 0, 3);
    scheds[idx].hour   = constrain((int)h, 0, 23);
    scheds[idx].minute = constrain((int)m, 0, 59);
    scheds[idx].durSec = constrain((int)dur, 1, 86400);
    scheds[idx].lastDay = -1;
    saveSchedules();
    addEventLog("AI đã cài đặt lịch hẹn giờ");
    char b[120];
    snprintf(b, sizeof(b), "Đã cài lịch #%d: Bật %s lúc %02d:%02d trong %d giây.",
             idx + 1, RELAY_NAMES[scheds[idx].dev], scheds[idx].hour, scheds[idx].minute, scheds[idx].durSec);
    return String(b);
  }
  return "Hàm không được hỗ trợ.";
}

void tgAskAI(long long chatId, const String& rawQuestion) {
  if (strncmp(AI_API_KEY, "DAN_", 4) == 0 || strlen(AI_API_KEY) < 20) {
    tgReply(chatId, "Chưa cài API key cho AI trong code.");
    return;
  }
  if (aiLastAt != 0 && millis() - aiLastAt < 4000) {
    tgReply(chatId, "Bạn hỏi nhanh quá, đợi vài giây rồi hỏi lại nhé.");
    return;
  }
  aiLastAt = millis();
  String q = rawQuestion;
  if (q.length() > 500) q.remove(500);

  const char* wtxt = (waterState == W_EMPTY) ? "cạn" : (waterState == W_FULL) ? "đầy" : "bình thường";
  char soilS[24];
  if (soilFault) snprintf(soilS, sizeof(soilS), "lỗi cảm biến");
  else           snprintf(soilS, sizeof(soilS), "%d%%", soilPct);

  String trendStr = "Chưa có nhiều lịch sử.";
  if (histCount >= 2) {
    int oldest = (histCount == HIST_MAX) ? histHead : 0;
    int newest = (histHead - 1 + HIST_MAX) % HIST_MAX;
    char tb[160];
    snprintf(tb, sizeof(tb), "Xu hướng từ %s đến %s: Nhiệt độ %.1f->%.1f°C, Độ ẩm đất %d->%d%%, Ánh sáng %d->%d%%.",
             hist[oldest].ts, hist[newest].ts, hist[oldest].t, hist[newest].t,
             hist[oldest].soil, hist[newest].soil, hist[oldest].light, hist[newest].light);
    trendStr = String(tb);
  }

  char ctx[1100];
  snprintf(ctx, sizeof(ctx),
    "Bạn là trợ lý của hệ thống Vườn Thông Minh dùng ESP32. Giờ hiện tại: %s. "
    "Thông số hiện tại: Nhiệt độ %.1f°C, Độ ẩm KK %.0f%%, Độ ẩm đất %s, Ánh sáng %d%%, Mực nước %.1fcm (%s). "
    "%s "
    "Chế độ: %s. Trạng thái: Bơm 1=%s, Đèn=%s, Quạt=%s, Bơm 2=%s. "
    "Ngưỡng tự động: Bơm 1 bật khi đất < %.0f%%, Quạt bật khi nhiệt > %.0f°C. "
    "Nếu người dùng yêu cầu bật/tắt thiết bị, đổi chế độ hoặc hẹn giờ, hãy gọi hàm công cụ tương ứng. "
    "Nếu người dùng hỏi phân tích hoặc tư vấn, hãy dựa vào số liệu và xu hướng lịch sử để trả lời tiếng Việt ngắn gọn dưới 120 từ, không dùng markdown.",
    getNowStr(false).c_str(), temp, hum, soilS, lightPct, distanceCm, wtxt,
    trendStr.c_str(), autoMode ? "TỰ ĐỘNG" : "THỦ CÔNG",
    relayState[0] ? "BẬT" : "TẮT", relayState[1] ? "BẬT" : "TẮT",
    relayState[2] ? "BẬT" : "TẮT", relayState[3] ? "BẬT" : "TẮT",
    soilOn, tempOn);

  const char* toolsJson =
    "\"tools\":[{\"functionDeclarations\":["
      "{\"name\":\"control_device\",\"description\":\"Bật hoặc tắt thiết bị trong vườn (0=Bơm 1, 1=Đèn LED, 2=Quạt, 3=Bơm 2)\","
       "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"device\":{\"type\":\"INTEGER\"},\"state\":{\"type\":\"BOOLEAN\"}},\"required\":[\"device\",\"state\"]}},"
      "{\"name\":\"set_mode\",\"description\":\"Đổi chế độ hoạt động giữa tự động (auto) và thủ công (manual)\","
       "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"mode\":{\"type\":\"STRING\",\"enum\":[\"auto\",\"manual\"]}},\"required\":[\"mode\"]}},"
      "{\"name\":\"set_schedule\",\"description\":\"Cài đặt lịch hẹn giờ bật thiết bị (slot 0-3, device 0-3, hour 0-23, minute 0-59, duration giây)\","
       "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"slot\":{\"type\":\"INTEGER\"},\"device\":{\"type\":\"INTEGER\"},\"hour\":{\"type\":\"INTEGER\"},\"minute\":{\"type\":\"INTEGER\"},\"duration\":{\"type\":\"INTEGER\"}},\"required\":[\"device\",\"hour\",\"minute\",\"duration\"]}}"
    "]}]";

  String body = String("{\"contents\":[{\"role\":\"user\",\"parts\":[{\"text\":\"") +
                jsonEscape(ctx) + "\\nNgười dùng: " + jsonEscape(q.c_str()) + "\"}]}]," +
                String(toolsJson) + ",\"generationConfig\":{\"maxOutputTokens\":512}}";
  String url = String("https://generativelanguage.googleapis.com/v1beta/models/") + AI_MODEL + ":generateContent";
  String resp;
  int code = tgRequest(url, &body, resp, 25000, "x-goog-api-key", AI_API_KEY);
  if (code != 200) {
    char buf[120];
    snprintf(buf, sizeof(buf), "⚠️ Không gọi được AI (mã lỗi %d).", code);
    tgReply(chatId, buf);
    return;
  }

  int fcIdx = resp.indexOf("\"functionCall\"");
  if (fcIdx >= 0) {
    String fnName;
    if (jsonGetString(resp, "name", fcIdx, -1, fnName)) {
      int argsPos = resp.indexOf("\"args\"", fcIdx);
      String execResult = executeAiTool(fnName, resp, argsPos >= 0 ? argsPos : fcIdx);
      tgReply(chatId, ("🤖 " + execResult).c_str());
      return;
    }
  }

  String ans;
  if (!jsonGetString(resp, "text", 0, -1, ans) || ans.length() == 0) {
    tgReply(chatId, "AI không trả lời được câu này. Hãy thử diễn đạt lại.");
    return;
  }
  if (ans.length() > 3800) ans.remove(3800);
  tgPushRaw(chatId, ans);
}

void tgHandleIncoming(long long chatId, String text) {
  text.replace("\\/", "/");
  if (!isOwner(chatId) && !isViewer(chatId)) {
    char b[96];
    snprintf(b, sizeof(b), "Bạn chưa được cấp quyền. ID của bạn là: %lld", chatId);
    tgReply(chatId, b);
    return;
  }
  if (text.length() == 0) return;
  if (text[0] == '/') {
    TgCmd c;
    c.chatId = chatId;
    size_t n = 0;
    for (size_t i = 0; i < text.length() && n < sizeof(c.text) - 1; i++) {
      char ch = text[i];
      if (ch == ' ' || ch == '@' || ch == '\\') break;
      c.text[n++] = (char)tolower((unsigned char)ch);
    }
    c.text[n] = 0;
    xQueueSend(tgCmdQ, &c, 0);
  } else {
    if (!isOwner(chatId)) { tgReply(chatId, "Bạn chỉ có quyền xem. Gõ /status."); return; }
    tgAskAI(chatId, text);
  }
}

void tgPoll() {
  String url = String("https://api.telegram.org/bot") + BOT_TOKEN + "/getUpdates?limit=5&timeout=0";
  url += tgFirstPoll ? String("&offset=-1") : String("&offset=") + String(tgOffset);
  String resp;
  int code = tgRequest(url, NULL, resp, 8000);
  if (code != 200) return;
  int pos = 0;
  while (true) {
    int uIdx = resp.indexOf("\"update_id\":", pos);
    if (uIdx < 0) break;
    long long uid = strtoll(resp.c_str() + uIdx + 12, NULL, 10);
    int nextU = resp.indexOf("\"update_id\":", uIdx + 12);
    if (tgFirstPoll) {
      tgOffset = uid + 1;
    } else {
      tgOffset = uid + 1;
      long long chatId = 0;
      String text;
      int chatPos = resp.indexOf("\"chat\":", uIdx);
      if (chatPos > 0 && (nextU < 0 || chatPos < nextU)) {
        if (jsonGetLong(resp, "\"id\":", chatPos, nextU, chatId) &&
            jsonGetString(resp, "text", chatPos, nextU, text)) {
          tgHandleIncoming(chatId, text);
        }
      }
    }
    if (nextU < 0) break;
    pos = nextU;
  }
  tgFirstPoll = false;
}

void tgTask(void* pv) {
  unsigned long lastPoll = 0;
  for (;;) {
    if (WiFi.status() == WL_CONNECTED) {
      if (triggerReportNow) {
        triggerReportNow = false;
        sendDailySummaryReport();
      }
      TgMsg m;
      while (xQueueReceive(tgOutQ, &m, 0) == pdTRUE) {
        if (m.chatId == 0) tgSendAll(m.body);
        else               tgSendOne(m.chatId, m.body);
        free(m.body);
      }
      if (millis() - lastPoll >= 2500) {
        lastPoll = millis();
        tgPoll();
      }
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// ======================= 14. SETUP & LOOP =======================
void setup() {
  Serial.begin(115200);
  pinMode(PIN_TRIG, OUTPUT);
  pinMode(PIN_ECHO, INPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  if (LDR_DIGITAL) pinMode(PIN_LDR, INPUT);
  analogSetPinAttenuation(PIN_SOIL, ADC_11db);
  analogSetPinAttenuation(PIN_LDR, ADC_11db);
  for (int i = 0; i < 4; i++) {
    pinMode(RELAY_PIN[i], OUTPUT);
    digitalWrite(RELAY_PIN[i], RELAY_OFF);
  }

  dht.begin();
  lcd.init();
  lcd.backlight();
  lcdLine(0, "== VUON THONG MINH ==");
  lcdLine(1, "ESP32 + Kalman + AI");
  lcdLine(2, "Dang ket noi WiFi...");
  lcdLine(3, "");

  loadSettings();
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
    delay(400);
  }
  if (WiFi.status() == WL_CONNECTED) {
    wifiWasUp = true;
    configTime(GMT_OFFSET, DST_OFFSET, NTP_SERVER);
    struct tm ti;
    getLocalTime(&ti, 3000);
  }

  addEventLog("Hệ thống khởi động");
  readSlowDhtSensor();
  for (int i = 0; i < 5; i++) { readFastSensors(); delay(40); }
  addHistory();
  updateWater();
  runAuto();
  writeOutputs("Khởi động");
  updateLcd();
  setupServer();

  tgOutQ = xQueueCreate(12, sizeof(TgMsg));
  tgCmdQ = xQueueCreate(8, sizeof(TgCmd));
  xTaskCreatePinnedToCore(tgTask, "tgTask", 14336, NULL, 1, NULL, 0);
  if (wifiWasUp) tgBroadcast("🌱 Hệ thống Vườn Thông Minh đã khởi động!");
}

void loop() {
  server.handleClient();
  handleBeep();
  tgProcessCommands();

  unsigned long now = millis();
  if (now - lastFastSensor >= 400) {
    lastFastSensor = now;
    readFastSensors();
    updateWater();
    runAuto();
    writeOutputs("Tự động");
  }
  if (now - lastDht >= 2500) {
    lastDht = now;
    readSlowDhtSensor();
  }
  if (now - lastSchedCheck >= 1000) {
    lastSchedCheck = now;
    checkSchedules();
  }
  if (now - lastHist >= HIST_INTERVAL) {
    lastHist = now;
    addHistory();
  }
  if (now - lastLcd >= 1000) {
    lastLcd = now;
    updateLcd();
  }
  if (now - lastWifi >= 5000) {
    lastWifi = now;
    bool up = (WiFi.status() == WL_CONNECTED);
    if (!up) {
      WiFi.reconnect();
    } else if (!wifiWasUp) {
      configTime(GMT_OFFSET, DST_OFFSET, NTP_SERVER);
    }
    wifiWasUp = up;
  }
}