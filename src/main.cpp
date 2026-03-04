// ══════════════════════════════════════════════════════════════
//  كاشف النجاسات — Faeces Detector v2.0
//  ESP-12E + JW01 TVOC + Telegram (Arabic)
//  Features: light-sleep, soft/hard alerts, hourly stats
// ══════════════════════════════════════════════════════════════

#include <Arduino.h>
#include <SoftwareSerial.h>
#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecure.h>

// ── Credentials (replaced with placeholders before git push) ─
static const char *WIFI_SSID = "YOUR_WIFI_SSID";
static const char *WIFI_PASS = "YOUR_WIFI_PASS";
static const char *BOT_TOKEN = "YOUR_BOT_TOKEN";
static const char *CHAT_ID   = "YOUR_CHAT_ID";

// ── Thresholds ───────────────────────────────────────────────
static constexpr float SOFT_THRESHOLD  = 2.00f; // تنبيه خفيف  mg/m³
static constexpr float HARD_THRESHOLD  = 3.00f; // تنبيه شديد  mg/m³
static constexpr float CLEAR_THRESHOLD = 1.50f; // الهواء نظيف mg/m³
static constexpr uint32_t ALERT_COOLDOWN_MS = 60000;  // 60 s
static constexpr uint32_t HOURLY_MS         = 3600000; // 1 h
static constexpr uint32_t HEARTBEAT_MS      = 30000;   // 30 s

// ── Alert levels ─────────────────────────────────────────────
enum AlertLevel : uint8_t { LEVEL_CLEAR, LEVEL_SOFT, LEVEL_HARD };
static AlertLevel alertLevel = LEVEL_CLEAR;

// ── Sensor UART (JW01 @ 9600 baud) ──────────────────────────
static constexpr uint8_t SENS_RX = 4; // D2 ← sensor A (TX)
static constexpr uint8_t SENS_TX = 5; // D1 → sensor B (RX)
static SoftwareSerial sensorSerial(SENS_RX, SENS_TX);

// ── Frame parser ─────────────────────────────────────────────
static uint8_t  frameBuf[6];
static uint8_t  frameIdx   = 0;
static uint32_t frameCount = 0;

// ── Moving average (8 samples) ──────────────────────────────
static constexpr uint8_t AVG_N = 8;
static float  avgRing[AVG_N];
static uint8_t avgIdx = 0, avgCnt = 0;

static inline void pushAvg(float v) {
  avgRing[avgIdx] = v;
  avgIdx = (avgIdx + 1) % AVG_N;
  if (avgCnt < AVG_N) avgCnt++;
}

static float getAvg() {
  if (!avgCnt) return 0.0f;
  float s = 0;
  for (uint8_t i = 0; i < avgCnt; i++) s += avgRing[i];
  return s / avgCnt;
}

// ── Hourly statistics ────────────────────────────────────────
static constexpr uint16_t STATS_MAX = 3600; // ~1 sample/s × 1 h
static float    statsArr[STATS_MAX];
static uint16_t statsCnt = 0;
static float    statsMin = 999.0f, statsMax = 0.0f, statsSum = 0.0f;

static void statsReset() {
  statsCnt = 0;
  statsMin = 999.0f;
  statsMax = 0.0f;
  statsSum = 0.0f;
}

static void statsPush(float v) {
  if (statsCnt < STATS_MAX) statsArr[statsCnt] = v;
  statsCnt++;
  statsSum += v;
  if (v < statsMin) statsMin = v;
  if (v > statsMax) statsMax = v;
}

// simple insertion-sort on small copy to find median
static float statsMedian() {
  uint16_t n = (statsCnt < STATS_MAX) ? statsCnt : STATS_MAX;
  if (!n) return 0.0f;
  // partial sort — find middle element only
  uint16_t mid = n / 2;
  // use selection approach for memory safety (no extra alloc)
  // since array already stored, sort in-place (will be reset anyway)
  for (uint16_t i = 0; i <= mid; i++) {
    uint16_t minI = i;
    for (uint16_t j = i + 1; j < n; j++) {
      if (statsArr[j] < statsArr[minI]) minI = j;
    }
    if (minI != i) { float t = statsArr[i]; statsArr[i] = statsArr[minI]; statsArr[minI] = t; }
  }
  return (n & 1) ? statsArr[mid] : (statsArr[mid - 1] + statsArr[mid]) * 0.5f;
}

// ── Timers ───────────────────────────────────────────────────
static uint32_t lastAlertMs   = 0;
static uint32_t lastHeartbeat = 0;
static uint32_t lastHourly    = 0;
static bool     startupSent   = false;

// ══════════════════════════════════════════════════════════════
//  WiFi
// ══════════════════════════════════════════════════════════════
static void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  Serial.print(F("[WiFi] جاري الاتصال..."));
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  for (uint8_t i = 0; i < 30 && WiFi.status() != WL_CONNECTED; i++) {
    delay(500); yield(); Serial.print('.');
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf_P(PSTR(" OK  IP=%s\n"), WiFi.localIP().toString().c_str());
  } else {
    Serial.println(F(" فشل"));
  }
}

// ══════════════════════════════════════════════════════════════
//  Telegram helper (BearSSL, small buffers)
// ══════════════════════════════════════════════════════════════
static bool sendTelegram(const char *text) {
  if (WiFi.status() != WL_CONNECTED) { Serial.println(F("[TG] لا يوجد WiFi")); return false; }
  Serial.printf_P(PSTR("[TG] heap=%u …"), ESP.getFreeHeap());
  yield();

  BearSSL::WiFiClientSecure cli;
  cli.setInsecure();
  cli.setBufferSizes(512, 512);

  HTTPClient http;
  char url[120];
  snprintf_P(url, sizeof(url), PSTR("https://api.telegram.org/bot%s/sendMessage"), BOT_TOKEN);

  if (!http.begin(cli, url)) { Serial.println(F(" begin!")); return false; }
  http.addHeader(F("Content-Type"), F("application/json"));
  http.setTimeout(10000);

  char body[500];
  snprintf_P(body, sizeof(body),
    PSTR("{\"chat_id\":\"%s\",\"text\":\"%s\",\"parse_mode\":\"HTML\"}"),
    CHAT_ID, text);

  int code = http.POST(body);
  yield();
  bool ok = (code == 200);
  Serial.printf_P(PSTR(" HTTP %d  heap=%u\n"), code, ESP.getFreeHeap());
  http.end();
  cli.stop();
  return ok;
}

// ══════════════════════════════════════════════════════════════
//  Arabic alert messages
// ══════════════════════════════════════════════════════════════
static void sendSoftAlert(float tvoc) {
  char m[220];
  snprintf_P(m, sizeof(m),
    PSTR("&#9888;&#65039; <b>تنبيه خفيف — رائحة مشبوهة</b>\\n"
         "&#128203; مستوى TVOC: %.2f ملغ/م³\\n"
         "&#9888; الحد الخفيف: %.2f ملغ/م³\\n"
         "&#128336; وقت التشغيل: %lu ث"),
    tvoc, SOFT_THRESHOLD, millis() / 1000);
  sendTelegram(m);
}

static void sendHardAlert(float tvoc) {
  char m[250];
  snprintf_P(m, sizeof(m),
    PSTR("&#128168; <b>تنبيه شديد — نجاسة مكتشفة!</b> &#128168;\\n"
         "&#128203; مستوى TVOC: %.2f ملغ/م³\\n"
         "&#128308; الحد الشديد: %.2f ملغ/م³\\n"
         "&#9888; يرجى التنظيف فوراً!\\n"
         "&#128336; وقت التشغيل: %lu ث"),
    tvoc, HARD_THRESHOLD, millis() / 1000);
  sendTelegram(m);
}

static void sendClearNotice(float tvoc) {
  char m[150];
  snprintf_P(m, sizeof(m),
    PSTR("&#9989; <b>الهواء نظيف</b>\\n"
         "&#127811; مستوى TVOC: %.2f ملغ/م³\\n"
         "الوضع طبيعي"),
    tvoc);
  sendTelegram(m);
}

static void sendStartup() {
  char m[200];
  snprintf_P(m, sizeof(m),
    PSTR("&#128640; <b>كاشف النجاسات يعمل</b>\\n"
         "&#9888; تنبيه خفيف: %.2f ملغ/م³\\n"
         "&#128308; تنبيه شديد: %.2f ملغ/م³\\n"
         "&#127760; IP: %s"),
    SOFT_THRESHOLD, HARD_THRESHOLD,
    WiFi.localIP().toString().c_str());
  sendTelegram(m);
}

// ── Hourly stats report ─────────────────────────────────────
static void sendHourlyReport() {
  uint16_t n = statsCnt;
  if (!n) return;
  float avg = statsSum / n;
  float med = statsMedian();
  char m[350];
  snprintf_P(m, sizeof(m),
    PSTR("&#128202; <b>التقرير الساعي — ملخص جودة الهواء</b>\\n"
         "&#128200; المتوسط (avg): %.2f ملغ/م³\\n"
         "&#128201; الوسيط (median): %.2f ملغ/م³\\n"
         "&#128308; الأعلى (peak): %.2f ملغ/م³\\n"
         "&#128309; الأدنى (lowest): %.2f ملغ/م³\\n"
         "&#128203; عدد القراءات: %u\\n"
         "&#128336; فترة: ساعة واحدة"),
    avg, med, statsMax, statsMin, n);
  sendTelegram(m);
  statsReset();
}

// ══════════════════════════════════════════════════════════════
//  Process one JW01 6-byte frame
// ══════════════════════════════════════════════════════════════
static void processFrame() {
  frameCount++;
  float    tvoc = frameBuf[1] * 0.01f;
  uint16_t sec  = ((uint16_t)frameBuf[3] << 8) | frameBuf[4];

  pushAvg(tvoc);
  statsPush(tvoc);
  float avg = getAvg();

  Serial.printf_P(PSTR("[JW01 #%lu] TVOC=%.2f avg=%.2f sec=%u"),
                  frameCount, tvoc, avg, sec);

  uint32_t now = millis();
  bool cooldownOk = (now - lastAlertMs >= ALERT_COOLDOWN_MS);

  if (avg >= HARD_THRESHOLD && alertLevel != LEVEL_HARD) {
    alertLevel = LEVEL_HARD;
    Serial.print(F(" >>> شديد!"));
    if (cooldownOk) { lastAlertMs = now; sendHardAlert(avg); }
  } else if (avg >= SOFT_THRESHOLD && avg < HARD_THRESHOLD && alertLevel == LEVEL_CLEAR) {
    alertLevel = LEVEL_SOFT;
    Serial.print(F(" >>> خفيف"));
    if (cooldownOk) { lastAlertMs = now; sendSoftAlert(avg); }
  } else if (avg < CLEAR_THRESHOLD && alertLevel != LEVEL_CLEAR) {
    AlertLevel prev = alertLevel;
    alertLevel = LEVEL_CLEAR;
    Serial.print(F(" >>> نظيف"));
    if (cooldownOk && prev != LEVEL_CLEAR) { lastAlertMs = now; sendClearNotice(avg); }
  }
  Serial.println();
}

// ══════════════════════════════════════════════════════════════
//  Light-sleep helper — saves ~15 mA between reads
// ══════════════════════════════════════════════════════════════
static inline void lightSleep(uint32_t us) {
  wifi_set_sleep_type(LIGHT_SLEEP_T);
  delay(us / 1000);   // delay() enters light-sleep automatically
}

// ══════════════════════════════════════════════════════════════
//  Setup
// ══════════════════════════════════════════════════════════════
void setup() {
  Serial.begin(115200);
  delay(2000);
  Serial.println();
  Serial.println(F("========================================"));
  Serial.println(F("  كاشف النجاسات v2.0"));
  Serial.println(F("  ESP-12E + JW01 + Telegram"));
  Serial.println(F("========================================"));
  Serial.printf_P(PSTR("  Heap: %u\n"), ESP.getFreeHeap());

  WiFi.persistent(false);        // don't wear flash with wifi creds
  WiFi.setAutoReconnect(true);   // auto reconnect in background
  wifi_set_sleep_type(LIGHT_SLEEP_T); // enable light-sleep from start

  connectWiFi();

  sensorSerial.begin(9600);
  statsReset();

  Serial.println(F("[UART] المستشعر يعمل على 9600 baud"));
  Serial.println(F("في انتظار البيانات...\n"));
}

// ══════════════════════════════════════════════════════════════
//  Main loop
// ══════════════════════════════════════════════════════════════
void loop() {
  // ── Deferred startup Telegram ──
  if (!startupSent && WiFi.status() == WL_CONNECTED) {
    startupSent = true;
    sendStartup();
  }

  // ── Read sensor frames ──
  while (sensorSerial.available()) {
    uint8_t b = sensorSerial.read();
    if (frameIdx == 0) { if (b == 0xFF) frameBuf[frameIdx++] = b; continue; }
    frameBuf[frameIdx++] = b;
    if (frameIdx >= 6) {
      if (frameBuf[2] == 0x2C && frameBuf[5] == 0x03) processFrame();
      frameIdx = 0;
    }
  }

  uint32_t now = millis();

  // ── Heartbeat every 30 s ──
  if (now - lastHeartbeat >= HEARTBEAT_MS) {
    lastHeartbeat = now;
    Serial.printf_P(PSTR("[حالة] up=%lus  frames=%lu  avg=%.2f  level=%u  wifi=%s  heap=%u\n"),
                    now / 1000, frameCount, getAvg(), alertLevel,
                    WiFi.status() == WL_CONNECTED ? "OK" : "OFF",
                    ESP.getFreeHeap());
    if (WiFi.status() != WL_CONNECTED) connectWiFi();
  }

  // ── Hourly report ──
  if (now - lastHourly >= HOURLY_MS) {
    lastHourly = now;
    sendHourlyReport();
  }

  // ── Light-sleep between sensor reads (~1 Hz) ──
  // The JW01 sends frames at ~1/s; sleep briefly to save power
  yield();
  lightSleep(50000); // 50 ms light-sleep (~15 mA savings)
}
