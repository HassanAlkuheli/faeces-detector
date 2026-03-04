// ══════════════════════════════════════════════════════════════
//  كاشف النجاسات — Faeces Detector v3.0
//  ESP-12E  +  JW01 TVOC (UART 9600)  +  Telegram
//
//  Detection algorithm (no ML, low RAM):
//    1. Warm-up    (120 s) — discard sensor readings
//    2. Calibration ( 60 s) — compute average baseline
//    3. Exponential smoothing (α = 0.2)
//    4. Alert when:  smoothed > baseline + 1.2 mg/m³
//                    AND rising slope > 0.3 detected
//                    AND elevated for ≥ 5 consecutive readings
//    5. Cooldown    (2 min) — silence repeated alerts
//    6. Auto-drift  baseline during idle periods
//
//  Memory: O(1) — no large arrays, ~29 KB static RAM
//  Heap guard sends Telegram warning if free heap drops
// ══════════════════════════════════════════════════════════════

#include <Arduino.h>
#include <SoftwareSerial.h>
#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecure.h>

// ── Credentials (replace with your own) ──────────────────────
static const char *WIFI_SSID = "YOUR_WIFI_SSID";
static const char *WIFI_PASS = "YOUR_WIFI_PASS";
static const char *BOT_TOKEN = "YOUR_BOT_TOKEN";
static const char *CHAT_ID   = "YOUR_CHAT_ID";

// ══════════════════════════════════════════════════════════════
//  Algorithm configuration — all compile-time constants
// ══════════════════════════════════════════════════════════════
enum Phase : uint8_t { PHASE_WARMUP, PHASE_CALIBRATE, PHASE_RUNNING };

static constexpr uint32_t WARMUP_MS    = 120000;  // 2 min sensor stabilization
static constexpr uint32_t CALIBRATE_MS =  60000;  // 1 min baseline collection
static constexpr uint32_t COOLDOWN_MS  = 120000;  // 2 min post-alert silence
static constexpr uint32_t HOURLY_MS    = 3600000; // 1 h  stats report
static constexpr uint32_t HEARTBEAT_MS =  30000;  // 30 s serial status

static constexpr float    EXP_ALPHA      = 0.2f;  // smoothing weight (new)
static constexpr float    DETECT_OFFSET  = 1.2f;  // mg/m³ above baseline
static constexpr float    SLOPE_THRESH   = 0.3f;  // minimum rising slope
static constexpr uint8_t  CONSEC_NEED    = 5;     // consecutive elevated reads
static constexpr float    BASELINE_DRIFT = 0.001f;// auto-adjust rate/sample
static constexpr float    CLEAR_MARGIN   = 0.5f;  // drop to bl + this → clear

static constexpr uint32_t HEAP_WARN = 15000; // bytes — Telegram warning
static constexpr uint32_t HEAP_CRIT =  8000; // bytes — serial-only alert

// ══════════════════════════════════════════════════════════════
//  Hardware — JW01 TVOC sensor on SoftwareSerial
//  6-byte UART frame @ 9600 baud, ~1 Hz:
//  [0xFF] [TVOC_raw] [0x2C] [SEC_H] [SEC_L] [0x03]
//  TVOC = TVOC_raw × 0.01 → mg/m³
// ══════════════════════════════════════════════════════════════
static constexpr uint8_t SENS_RX = 4; // D2 ← sensor pin A (TX)
static constexpr uint8_t SENS_TX = 5; // D1 → sensor pin B (RX)
static SoftwareSerial sensorSerial(SENS_RX, SENS_TX);

// ── Frame parser (6-byte, zero-alloc) ────────────────────────
static uint8_t  frameBuf[6];
static uint8_t  frameIdx   = 0;
static uint32_t frameCount = 0;

// ── Phase & timing ───────────────────────────────────────────
static Phase    phase        = PHASE_WARMUP;
static uint32_t phaseStartMs = 0;
static uint32_t lastAlertMs  = 0;
static uint32_t lastHeartMs  = 0;
static uint32_t lastHourlyMs = 0;
static bool     startupSent  = false;

// ── Calibration ──────────────────────────────────────────────
static float    calSum   = 0.0f;
static uint16_t calCount = 0;
static float    baseline = 0.0f;

// ── Exponential smoothing & detection ────────────────────────
static float   smoothed     = 0.0f;
static float   prevSmoothed = 0.0f;
static uint8_t consecCount  = 0;
static bool    slopeFlag    = false; // rising slope seen this run
static bool    alertActive  = false;

// ── Heap tracking ────────────────────────────────────────────
static uint32_t initialHeap  = 0;
static uint32_t minHeapSeen  = UINT32_MAX;
static bool     heapWarnSent = false;

// ── Hourly statistics — O(1), no array ───────────────────────
static uint16_t hCount = 0;
static float    hSum   = 0.0f;
static float    hMin   = 999.0f;
static float    hMax   = 0.0f;

static void hReset() {
  hCount = 0; hSum = 0.0f; hMin = 999.0f; hMax = 0.0f;
}

static void hPush(float v) {
  hCount++;
  hSum += v;
  if (v < hMin) hMin = v;
  if (v > hMax) hMax = v;
}

// ══════════════════════════════════════════════════════════════
//  WiFi
// ══════════════════════════════════════════════════════════════
static void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  Serial.print(F("[WiFi] جاري الاتصال..."));
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  for (uint8_t i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) {
    delay(500); yield(); Serial.print('.');
  }
  if (WiFi.status() == WL_CONNECTED)
    Serial.printf_P(PSTR(" OK  IP=%s\n"), WiFi.localIP().toString().c_str());
  else
    Serial.println(F(" فشل!"));
}

// ══════════════════════════════════════════════════════════════
//  Telegram — BearSSL, 512-byte TLS buffers, zero heap leak
// ══════════════════════════════════════════════════════════════
static bool sendTelegram(const char *text) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(F("[TG] لا يوجد WiFi"));
    return false;
  }
  uint32_t h0 = ESP.getFreeHeap();
  Serial.printf_P(PSTR("[TG] heap=%u → "), h0);
  yield();

  BearSSL::WiFiClientSecure cli;
  cli.setInsecure();
  cli.setBufferSizes(512, 512);

  HTTPClient http;
  char url[128];
  snprintf_P(url, sizeof(url),
    PSTR("https://api.telegram.org/bot%s/sendMessage"), BOT_TOKEN);

  if (!http.begin(cli, url)) {
    Serial.println(F("begin فشل!"));
    return false;
  }
  http.addHeader(F("Content-Type"), F("application/json"));
  http.setTimeout(10000);

  char body[512];
  snprintf_P(body, sizeof(body),
    PSTR("{\"chat_id\":\"%s\",\"text\":\"%s\",\"parse_mode\":\"HTML\"}"),
    CHAT_ID, text);

  int code = http.POST(body);
  yield();

  uint32_t h1 = ESP.getFreeHeap();
  Serial.printf_P(PSTR("HTTP %d  heap=%u (%+d)\n"),
    code, h1, (int32_t)(h1 - h0));

  http.end();
  cli.stop();
  return (code == 200);
}

// ══════════════════════════════════════════════════════════════
//  Telegram messages (Arabic)
// ══════════════════════════════════════════════════════════════
static void sendStartup() {
  char m[300];
  snprintf_P(m, sizeof(m),
    PSTR("&#128640; <b>كاشف النجاسات v3.0</b>\\n"
         "&#9201; الإحماء: %u ث\\n"
         "&#128200; المعايرة: %u ث\\n"
         "&#128203; عتبة: baseline + %.1f\\n"
         "&#128200; الانحدار: > %.1f\\n"
         "&#127760; IP: %s\\n"
         "&#128171; الذاكرة: %u بايت"),
    WARMUP_MS / 1000, CALIBRATE_MS / 1000,
    DETECT_OFFSET, SLOPE_THRESH,
    WiFi.localIP().toString().c_str(),
    ESP.getFreeHeap());
  sendTelegram(m);
}

static void sendCalibDone() {
  char m[280];
  snprintf_P(m, sizeof(m),
    PSTR("&#9989; <b>المعايرة اكتملت</b>\\n"
         "&#128200; خط الأساس: %.2f ملغ/م³\\n"
         "&#128203; العينات: %u\\n"
         "&#128308; حد التنبيه: %.2f ملغ/م³\\n"
         "&#128171; الذاكرة: %u بايت\\n"
         "الجهاز جاهز للكشف"),
    baseline, calCount, baseline + DETECT_OFFSET,
    ESP.getFreeHeap());
  sendTelegram(m);
}

static void sendAlert(float sm, float bl, float slope) {
  char m[350];
  snprintf_P(m, sizeof(m),
    PSTR("&#128168; <b>نجاسة مكتشفة!</b> &#128168;\\n"
         "&#128203; القراءة: %.2f ملغ/م³\\n"
         "&#128200; الأساس: %.2f ملغ/م³\\n"
         "&#128314; الفرق: +%.2f\\n"
         "&#128200; الانحدار: %+.3f\\n"
         "&#9888; يرجى التنظيف فوراً!\\n"
         "&#128336; التشغيل: %lu ث"),
    sm, bl, sm - bl, slope, millis() / 1000);
  sendTelegram(m);
}

static void sendClear(float sm, float bl) {
  char m[200];
  snprintf_P(m, sizeof(m),
    PSTR("&#9989; <b>الهواء نظيف</b>\\n"
         "&#127811; القراءة: %.2f ملغ/م³\\n"
         "&#128200; الأساس: %.2f ملغ/م³\\n"
         "الوضع طبيعي"),
    sm, bl);
  sendTelegram(m);
}

static void sendHourly() {
  if (!hCount) return;
  float avg = hSum / hCount;
  char m[350];
  snprintf_P(m, sizeof(m),
    PSTR("&#128202; <b>التقرير الساعي</b>\\n"
         "&#128200; المتوسط: %.2f ملغ/م³\\n"
         "&#128308; الأعلى: %.2f ملغ/م³\\n"
         "&#128309; الأدنى: %.2f ملغ/م³\\n"
         "&#128200; الأساس: %.2f ملغ/م³\\n"
         "&#128203; القراءات: %u\\n"
         "&#128171; الذاكرة: %u بايت"),
    avg, hMax, hMin, baseline, hCount, ESP.getFreeHeap());
  if (sendTelegram(m)) hReset(); // only reset on success
}

static void sendHeapWarn(uint32_t heap) {
  char m[260];
  snprintf_P(m, sizeof(m),
    PSTR("&#9888; <b>تحذير — الذاكرة منخفضة!</b>\\n"
         "&#128171; الحالية: %u بايت\\n"
         "&#128171; الأولية: %u بايت\\n"
         "&#128171; الأدنى: %u بايت\\n"
         "&#128308; الحد: %u بايت"),
    heap, initialHeap, minHeapSeen, HEAP_WARN);
  sendTelegram(m);
}

// ══════════════════════════════════════════════════════════════
//  Process one JW01 6-byte frame (state machine)
// ══════════════════════════════════════════════════════════════
static void processFrame() {
  frameCount++;
  float    tvoc = frameBuf[1] * 0.01f;
  uint16_t sec  = ((uint16_t)frameBuf[3] << 8) | frameBuf[4];
  uint32_t now  = millis();
  uint32_t elapsed = now - phaseStartMs;

  switch (phase) {

  // ── Phase 1: Warm-up — sensor stabilization (120 s) ──────
  case PHASE_WARMUP: {
    uint32_t remain = (elapsed < WARMUP_MS)
                    ? (WARMUP_MS - elapsed) / 1000 : 0;
    Serial.printf_P(
      PSTR("[إحماء #%lu] TVOC=%.2f  sec=%u  بقي=%lu ث\n"),
      frameCount, tvoc, sec, remain);

    if (elapsed >= WARMUP_MS) {
      phase    = PHASE_CALIBRATE;
      calSum   = 0.0f;
      calCount = 0;
      Serial.println(F("\n── بدء المعايرة (60 ثانية) ──"));
    }
    break;
  }

  // ── Phase 2: Baseline calibration (60 s) ─────────────────
  case PHASE_CALIBRATE: {
    calSum += tvoc;
    calCount++;
    uint32_t calElapsed = elapsed - WARMUP_MS;
    uint32_t remain = (calElapsed < CALIBRATE_MS)
                    ? (CALIBRATE_MS - calElapsed) / 1000 : 0;

    Serial.printf_P(
      PSTR("[معايرة #%lu] TVOC=%.2f  avg=%.2f  n=%u  بقي=%lu ث\n"),
      frameCount, tvoc, calSum / calCount, calCount, remain);

    if (calElapsed >= CALIBRATE_MS) {
      baseline     = calSum / calCount;
      smoothed     = baseline;
      prevSmoothed = baseline;
      phase        = PHASE_RUNNING;

      Serial.println();
      Serial.println(F("══ المعايرة اكتملت ══"));
      Serial.printf_P(PSTR("  baseline  = %.2f mg/m³\n"), baseline);
      Serial.printf_P(PSTR("  threshold = %.2f mg/m³\n\n"),
                      baseline + DETECT_OFFSET);
      sendCalibDone();
    }
    break;
  }

  // ── Phase 3: Active detection ────────────────────────────
  case PHASE_RUNNING: {

    // ① Exponential smoothing
    prevSmoothed = smoothed;
    smoothed = ((1.0f - EXP_ALPHA) * smoothed) + (EXP_ALPHA * tvoc);

    // ② Hourly statistics (O(1) — no array)
    hPush(smoothed);

    // ③ Detection conditions
    float slope    = smoothed - prevSmoothed;
    bool  elevated = (smoothed > baseline + DETECT_OFFSET);
    bool  rising   = (slope > SLOPE_THRESH);

    // Track consecutive elevated readings;
    // flag once a rising slope is seen during this run
    if (elevated) {
      if (consecCount < 255) consecCount++;
      if (rising) slopeFlag = true;
    } else {
      // Reset: odor dropped — restart consecutive counter
      consecCount = 0;
      slopeFlag   = false;
    }

    // ④ Trigger alert:
    //    5+ consecutive elevated  AND  slope was rising at some point
    bool cooldownOk = (lastAlertMs == 0)
                   || (now - lastAlertMs >= COOLDOWN_MS);

    if (consecCount >= CONSEC_NEED && slopeFlag
        && !alertActive && cooldownOk)
    {
      alertActive = true;
      lastAlertMs = now;
      Serial.println(F("  *** تنبيه — نجاسة مكتشفة! ***"));
      sendAlert(smoothed, baseline, slope);
    }

    // ⑤ Clear when smoothed drops back near baseline
    if (alertActive && smoothed < baseline + CLEAR_MARGIN) {
      alertActive = false;
      consecCount = 0;
      slopeFlag   = false;
      Serial.println(F("  *** الهواء نظيف ***"));
      sendClear(smoothed, baseline);
    }

    // ⑥ Auto-adjust baseline during idle (slow drift)
    if (!alertActive && consecCount == 0) {
      baseline = ((1.0f - BASELINE_DRIFT) * baseline)
               + (BASELINE_DRIFT * smoothed);
    }

    // Serial log
    Serial.printf_P(
      PSTR("[كشف #%lu] raw=%.2f sm=%.2f bl=%.2f "
           "d=%+.2f slope=%+.3f c=%u%s%s\n"),
      frameCount, tvoc, smoothed, baseline,
      smoothed - baseline, slope, consecCount,
      alertActive ? " !" : "",
      elevated    ? " ^" : "");

    break;
  }
  } // switch
}

// ══════════════════════════════════════════════════════════════
//  Heap monitor — runs every heartbeat (30 s)
//  Sends Telegram if heap drops below HEAP_WARN (15 KB)
//  Serial-only warning if below HEAP_CRIT (8 KB)
// ══════════════════════════════════════════════════════════════
static void checkHeap() {
  uint32_t heap = ESP.getFreeHeap();
  if (heap < minHeapSeen) minHeapSeen = heap;

  // Warning: heap low but still enough for TLS
  if (heap < HEAP_WARN && heap >= HEAP_CRIT && !heapWarnSent) {
    heapWarnSent = true;
    Serial.printf_P(PSTR("[!] الذاكرة منخفضة: %u بايت\n"), heap);
    sendHeapWarn(heap);
  }

  // Critical: too low for TLS — serial only
  if (heap < HEAP_CRIT) {
    Serial.printf_P(PSTR("[!!] ذاكرة حرجة: %u بايت!\n"), heap);
  }

  // Reset flag if heap recovers (e.g. after TLS cleanup)
  if (heap > HEAP_WARN * 2 && heapWarnSent) {
    heapWarnSent = false;
  }
}

// ══════════════════════════════════════════════════════════════
//  Setup
// ══════════════════════════════════════════════════════════════
void setup() {
  Serial.begin(115200);
  delay(2000);

  Serial.println();
  Serial.println(F("========================================"));
  Serial.println(F("  كاشف النجاسات v3.0"));
  Serial.println(F("  ESP-12E + JW01 TVOC + Telegram"));
  Serial.println(F("========================================"));

  initialHeap = ESP.getFreeHeap();
  minHeapSeen = initialHeap;
  Serial.printf_P(PSTR("  Heap: %u bytes\n\n"), initialHeap);

  // WiFi setup — no flash wear, auto-reconnect, light-sleep
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  wifi_set_sleep_type(LIGHT_SLEEP_T);

  connectWiFi();

  // Sensor UART
  sensorSerial.begin(9600);

  // Initialize timers
  phaseStartMs = millis();
  lastHourlyMs = millis();
  lastHeartMs  = millis();
  hReset();

  Serial.println(F("[UART] المستشعر جاهز — 9600 baud"));
  Serial.printf_P(PSTR(
    "[خوارزمية]\n"
    "  إحماء     = %u ث\n"
    "  معايرة    = %u ث\n"
    "  عتبة      = baseline + %.1f mg/m³\n"
    "  انحدار    > %.1f\n"
    "  تأكيد     = %u قراءات متتالية\n"
    "  تبريد     = %u ث\n\n"),
    WARMUP_MS / 1000, CALIBRATE_MS / 1000,
    DETECT_OFFSET, SLOPE_THRESH,
    CONSEC_NEED, COOLDOWN_MS / 1000);
}

// ══════════════════════════════════════════════════════════════
//  Main loop — minimal, no heap allocations
// ══════════════════════════════════════════════════════════════
void loop() {
  // ── Deferred startup message ──
  if (!startupSent && WiFi.status() == WL_CONNECTED) {
    startupSent = true;
    sendStartup();
  }

  // ── Read sensor bytes → assemble 6-byte frames ──
  while (sensorSerial.available()) {
    uint8_t b = sensorSerial.read();
    if (frameIdx == 0) {
      if (b == 0xFF) frameBuf[frameIdx++] = b;
      continue;
    }
    frameBuf[frameIdx++] = b;
    if (frameIdx >= 6) {
      if (frameBuf[2] == 0x2C && frameBuf[5] == 0x03)
        processFrame();
      frameIdx = 0;
    }
  }

  uint32_t now = millis();

  // ── Heartbeat (30 s) — status + heap check ──
  if (now - lastHeartMs >= HEARTBEAT_MS) {
    lastHeartMs = now;

    const char *ph = (phase == PHASE_WARMUP)    ? "WARMUP"
                   : (phase == PHASE_CALIBRATE)  ? "CALIB"
                                                 : "RUN";
    Serial.printf_P(PSTR(
      "[حالة] up=%lus  ph=%s  fr=%lu  bl=%.2f  sm=%.2f  "
      "alert=%u  c=%u  wifi=%s  heap=%u  min=%u\n"),
      now / 1000, ph, frameCount, baseline,
      smoothed, alertActive, consecCount,
      WiFi.status() == WL_CONNECTED ? "OK" : "X",
      ESP.getFreeHeap(), minHeapSeen);

    if (WiFi.status() != WL_CONNECTED) connectWiFi();
    checkHeap();
  }

  // ── Hourly report (only in RUNNING phase) ──
  if (phase == PHASE_RUNNING && (now - lastHourlyMs >= HOURLY_MS)) {
    lastHourlyMs = now;
    sendHourly();
  }

  // ── Light-sleep between reads (~15 mA savings) ──
  yield();
  delay(50); // enters light-sleep automatically with LIGHT_SLEEP_T
}
