#include <Arduino.h>
#include <DHT.h>
#include <esp_log.h>

#include "config.h"
#include "fan.h"
#include "LogCapture.h"
#include "sy210.h"
#include "ui.h"

#if ENABLE_WIFI
#include <WiFi.h>
#include "WiFiManager.h"
#include "OtaManager.h"
#endif

static const char* TAG = "MAIN";

// ===== 模式与状态 =====
enum Mode : uint8_t { MODE_AUTO, MODE_MANUAL_FULL, MODE_MANUAL_STOP };
enum CtrlState : uint8_t { ST_OFF, ST_ON, ST_STOPPING };

static Mode s_mode = MODE_AUTO;
static CtrlState s_state = ST_OFF;
static bool s_relayOn = false;
static bool s_fault = false;

static Sy210 s_sensor;
static DHT s_dht(PIN_DHT11, DHT11);

#if ENABLE_WIFI
// ===== WiFi & OTA =====
static WiFiManager wifiManager;
static OtaManager otaManager;
static bool s_wifiInitDone = false;
static bool s_wifiStartPending = true;   // loop 首次跑起来后再触发 WiFi 连接
static uint32_t s_wifiStartDelayMs = 2000;  // 屏幕先亮 2 秒再开始联网
#endif

// ===== 数据 =====
static uint16_t s_pmHist[PM_SAMPLE_AVG] = {0};
static uint8_t s_pmIdx = 0;
static uint8_t s_pmCount = 0;
static uint16_t s_pmAvg = 0;

static float s_temp = 0;
static float s_hum = 0;
static bool s_envValid = false;

static uint32_t s_bootMs = 0;
static uint32_t s_lastDhtMs = 0;
static uint32_t s_lastLogMs = 0;
static uint32_t s_lastUiMs = 0;
static uint32_t s_lastCtrlMs = 0;
static uint32_t s_onAccum = 0;
static uint32_t s_offAccum = 0;
static uint32_t s_stopMs = 0;
static uint32_t s_faultAccum = 0;

static bool warmedUp(uint32_t now) { return (now - s_bootMs) >= WARMUP_MS; }

static const char *modeText() {
  switch (s_mode) {
    case MODE_MANUAL_FULL: return "MAN-F";
    case MODE_MANUAL_STOP: return "MAN-S";
    default: return "AUTO";
  }
}

static void relayWrite(bool on) {
  if (on == s_relayOn) return;
  digitalWrite(PIN_12V_SW, on ? HIGH : LOW);
  s_relayOn = on;
  ESP_LOGI(TAG, "[RELAY] 12V %s", on ? "ON" : "OFF");
  LogCapture::printf("[RELAY] 12V %s\n", on ? "ON" : "OFF");
}

static uint8_t mapRange(uint16_t pm, uint16_t lo, uint16_t hi, uint8_t dlo, uint8_t dhi) {
  if (pm <= lo) return dlo;
  if (pm >= hi) return dhi;
  uint32_t span = (uint32_t)(dhi - dlo);
  return (uint8_t)(dlo + span * (pm - lo) / (hi - lo));
}

static uint8_t dutyForPm(uint16_t pm) {
  if (pm <= PM_OFF_THRESHOLD) return 0;
  if (pm < DUTY_BAND1_PM_HI) {
    return mapRange(pm, DUTY_BAND1_PM_LO, DUTY_BAND1_PM_HI, DUTY_BAND1_DUTY_LO, DUTY_BAND1_DUTY_HI);
  }
  if (pm < DUTY_BAND2_PM_HI) {
    return mapRange(pm, DUTY_BAND2_PM_LO, DUTY_BAND2_PM_HI, DUTY_BAND2_DUTY_LO, DUTY_BAND2_DUTY_HI);
  }
  return mapRange(pm, DUTY_BAND3_PM_LO, DUTY_BAND3_PM_HI, DUTY_BAND3_DUTY_LO, DUTY_BAND3_DUTY_HI);
}

static void resetAutoTimers() {
  s_onAccum = 0;
  s_offAccum = 0;
}

static void dhtTask(uint32_t now) {
  if (now - s_lastDhtMs < 2000) return;
  s_lastDhtMs = now;

  float t = s_dht.readTemperature();
  float h = s_dht.readHumidity();
  if (isnan(t) || isnan(h)) {
    if (s_envValid) ESP_LOGW(TAG, "[DHT] 读取失败，标记为无效");
    s_envValid = false;
    return;
  }
  s_temp = t;
  s_hum = h;
  s_envValid = true;
}

// ===== 触摸按键（三档时间窗口） =====
// < 300ms  短按 → AUTO↔MANUAL_FULL
// 500~3000ms 中按 → MANUAL_FULL↔MANUAL_STOP
// >= 3000ms 长按 → 进入配网/OTA 门户
static void touchTask(uint32_t now) {
  static bool pressed = false;
  static bool longFired = false;
  static uint32_t pressMs = 0;

  bool raw = (digitalRead(PIN_TOUCH) == TOUCH_ACTIVE_LEVEL);

  // 按下沿
  if (raw && !pressed) {
    pressed = true;
    pressMs = now;
    longFired = false;
    return;
  }

  // 长按触发（按住 >= 3s 立即进入配网门户）
  if (pressed && !longFired && (now - pressMs) >= TOUCH_LONG_MS) {
    longFired = true;
#if ENABLE_WIFI
    ESP_LOGI(TAG, "[TOUCH] 长按 -> 进入配网模式");
    LogCapture::printf("[TOUCH] 长按 -> 进入配网模式\n");
    wifiManager.startAPMode();
#else
    ESP_LOGI(TAG, "[TOUCH] 长按 -> WiFi 已禁用，跳过");
    LogCapture::printf("[TOUCH] 长按 -> WiFi 已禁用，跳过\n");
#endif
    return;
  }

  // 抬起沿
  if (!raw && pressed) {
    pressed = false;
    unsigned long dur = now - pressMs;

    if (longFired) return;  // 长按已触发过，忽略抬起

    if (dur < TOUCH_DEBOUNCE_MS) return;  // 抖动忽略

    if (dur < TOUCH_SHORT_MAX_MS) {
      s_mode = (s_mode == MODE_AUTO) ? MODE_MANUAL_FULL : MODE_AUTO;
      resetAutoTimers();
      ESP_LOGI(TAG, "[TOUCH] 短按 -> %s", modeText());
      LogCapture::printf("[TOUCH] 短按 -> %s\n", modeText());
    } else if (dur >= TOUCH_MID_MIN_MS) {
      if (s_mode == MODE_MANUAL_FULL) {
        s_mode = MODE_MANUAL_STOP;
      } else {
        s_mode = MODE_MANUAL_FULL;
      }
      ESP_LOGI(TAG, "[TOUCH] 中按 -> %s", modeText());
      LogCapture::printf("[TOUCH] 中按 -> %s\n", modeText());
    }
    // 300ms ~ 500ms 留空隙不触发，避免边界误判
  }
}

static void controlTask(uint32_t now) {
  uint32_t dt = now - s_lastCtrlMs;
  if (dt < 50) return;
  s_lastCtrlMs = now;

  if (s_mode == MODE_MANUAL_FULL) {
    relayWrite(true);
    fanSetDuty(100);
    s_state = ST_ON;
    return;
  }
  if (s_mode == MODE_MANUAL_STOP) {
    fanSetDuty(0);
    relayWrite(false);
    s_state = ST_OFF;
    resetAutoTimers();
    return;
  }

  if (!warmedUp(now) || !s_sensor.valid() || s_pmCount == 0) {
    fanSetDuty(0);
    relayWrite(false);
    s_state = ST_OFF;
    resetAutoTimers();
    return;
  }

  switch (s_state) {
    case ST_OFF:
      if (s_pmAvg >= PM_ON_THRESHOLD) {
        s_onAccum += dt;
        if (s_onAccum >= PM_START_CONFIRM_MS) {
          relayWrite(true);
          s_state = ST_ON;
          s_offAccum = 0;
          s_onAccum = 0;
          ESP_LOGI(TAG, "[CTRL] 启动，PM=%.0f -> duty=%u%%", (float)s_pmAvg, dutyForPm(s_pmAvg));
          LogCapture::printf("[CTRL] 启动，PM=%.0f -> duty=%u%%\n", (float)s_pmAvg, dutyForPm(s_pmAvg));
        }
      } else {
        s_onAccum = 0;
      }
      break;

    case ST_ON:
      if (s_pmAvg <= PM_OFF_THRESHOLD) {
        // 停机倒计时期间维持最低档，满 PM_STOP_HOLD_MS 才真正降档停机
        fanSetDuty(DUTY_MIN_PCT);
        s_offAccum += dt;
        if (s_offAccum >= PM_STOP_HOLD_MS) {
          fanSetDuty(0);
          s_state = ST_STOPPING;
          s_stopMs = now;
          ESP_LOGI(TAG, "[CTRL] 浓度持续偏低，占空比归零，准备断电");
          LogCapture::printf("[CTRL] 浓度持续偏低，占空比归零，准备断电\n");
        }
      } else {
        s_offAccum = 0;
        fanSetDuty(dutyForPm(s_pmAvg));
      }
      break;

    case ST_STOPPING:
      if (now - s_stopMs >= RELAY_OFF_DELAY_MS) {
        relayWrite(false);
        s_state = ST_OFF;
        resetAutoTimers();
        ESP_LOGI(TAG, "[CTRL] 已断电");
        LogCapture::printf("[CTRL] 已断电\n");
      }
      break;
  }
}

static void faultTask(uint32_t now) {
  static uint32_t lastMs = 0;
  uint32_t dt = now - lastMs;
  if (dt < 50) return;
  lastMs = now;

  bool suspect = (s_state == ST_ON) && fanDuty() >= FAN_FAULT_DUTY_PCT && fanRpm() == 0;
  if (suspect) {
    s_faultAccum += dt;
    if (!s_fault && s_faultAccum >= FAN_FAULT_MS) {
      s_fault = true;
      ESP_LOGW(TAG, "[FAN] 故障：指令占空比高但检测不到转速");
      LogCapture::printf("[FAN] 故障：指令占空比高但检测不到转速\n");
    }
  } else {
    s_faultAccum = 0;
    if (s_fault && fanRpm() > 0) {
      s_fault = false;
      ESP_LOGI(TAG, "[FAN] 转速已恢复");
      LogCapture::printf("[FAN] 转速已恢复\n");
    }
  }
}

static void pmTask() {
  if (!s_sensor.poll()) return;

  s_pmHist[s_pmIdx] = s_sensor.pm25();
  s_pmIdx = (uint8_t)((s_pmIdx + 1) % PM_SAMPLE_AVG);
  if (s_pmCount < PM_SAMPLE_AVG) s_pmCount++;

  uint32_t sum = 0;
  for (uint8_t i = 0; i < s_pmCount; i++) sum += s_pmHist[i];
  s_pmAvg = (uint16_t)(sum / s_pmCount);
}

static void uiTask(uint32_t now) {
  if (now - s_lastUiMs < 250) return;
  s_lastUiMs = now;

  UiData d;
  d.pm = s_pmAvg;
  d.pmValid = s_sensor.valid() && s_pmCount > 0;
  d.warmup = !warmedUp(now);
  d.temp = s_temp;
  d.hum = s_hum;
  d.envValid = s_envValid;
  d.duty = fanDuty();
  d.rpm = fanRpm();
  d.relayOn = s_relayOn;
  d.fault = s_fault;
  d.mode = modeText();
  uiUpdate(d);
}

static void logTask(uint32_t now) {
  if (now - s_lastLogMs < 1000) return;
  s_lastLogMs = now;

#if ENABLE_WIFI
  const char* wifiPart;
  if (wifiManager.isConnected()) {
    static char ipBuf[64];
    snprintf(ipBuf, sizeof(ipBuf), "WiFi=%s RSSI=%d OTA=%s",
             wifiManager.getLocalIP(), wifiManager.getRSSI(), FIRMWARE_VERSION);
    wifiPart = ipBuf;
  } else if (wifiManager.isAPStarted()) {
    static char apBuf[64];
    snprintf(apBuf, sizeof(apBuf), "AP=%s", wifiManager.getConfigSSID());
    wifiPart = apBuf;
  } else {
    wifiPart = "WiFi=未连接";
  }

  const char* fmt = "[LOG] PM=%u(avg=%u) T=%.1f H=%.0f duty=%u rpm=%u 12V=%s mode=%s %s frames=%lu err=%lu raw=%lu%s\n";
  Serial.printf(fmt,
                s_sensor.pm25(), s_pmAvg, s_temp, s_hum, fanDuty(), fanRpm(),
                s_relayOn ? "ON" : "OFF", modeText(), wifiPart,
                (unsigned long)s_sensor.frameCount(),
                (unsigned long)s_sensor.errorCount(),
                (unsigned long)s_sensor.rawCount(), s_fault ? " FAULT" : "");
  LogCapture::printf(fmt,
                     s_sensor.pm25(), s_pmAvg, s_temp, s_hum, fanDuty(), fanRpm(),
                     s_relayOn ? "ON" : "OFF", modeText(), wifiPart,
                     (unsigned long)s_sensor.frameCount(),
                     (unsigned long)s_sensor.errorCount(),
                     (unsigned long)s_sensor.rawCount(), s_fault ? " FAULT" : "");
#else
  const char* fmt = "[LOG] PM=%u(avg=%u) T=%.1f H=%.0f duty=%u rpm=%u 12V=%s mode=%s frames=%lu err=%lu raw=%lu%s\n";
  Serial.printf(fmt,
                s_sensor.pm25(), s_pmAvg, s_temp, s_hum, fanDuty(), fanRpm(),
                s_relayOn ? "ON" : "OFF", modeText(),
                (unsigned long)s_sensor.frameCount(),
                (unsigned long)s_sensor.errorCount(),
                (unsigned long)s_sensor.rawCount(), s_fault ? " FAULT" : "");
  LogCapture::printf(fmt,
                     s_sensor.pm25(), s_pmAvg, s_temp, s_hum, fanDuty(), fanRpm(),
                     s_relayOn ? "ON" : "OFF", modeText(),
                     (unsigned long)s_sensor.frameCount(),
                     (unsigned long)s_sensor.errorCount(),
                     (unsigned long)s_sensor.rawCount(), s_fault ? " FAULT" : "");
#endif
}

// 除 pmTask 以外的周期任务（loop 与 SSE 空闲回调共用）
static void restTasks(uint32_t now) {
  dhtTask(now);
  fanTick();
  touchTask(now);
  controlTask(now);
  faultTask(now);
  uiTask(now);
  logTask(now);
}

// SSE 长连接期间由 WiFiManager 回调，保证设备功能不中断
static void streamIdleTask() {
  uint32_t now = millis();
  pmTask();
  restTasks(now);
}

void setup() {
  pinMode(PIN_12V_SW, OUTPUT);
  digitalWrite(PIN_12V_SW, LOW);  // 上电默认 12V 断（安全状态：NMOS 截止）

  Serial.begin(115200);
  uint32_t waitMs = millis();
  while (!Serial && (millis() - waitMs) < 2000) {
    delay(10);
  }

  // ===== 日志捕获立刻启用，让后续所有日志都可通过 HTTP 查看 =====
  LogCapture::begin();

  pinMode(PIN_TOUCH, INPUT);

  uiBegin();

  // ===== 立即画一次初始 UI，屏幕先亮，不等 WiFi =====
  {
    UiData d = {};
    d.warmup = true;
    d.mode = "AUTO";
    uiUpdate(d);
  }

  fanInit();
  s_sensor.begin();
  s_dht.begin();

#if ENABLE_WIFI
  // ===== WiFi 基础初始化（仅加载 NVS 凭据，不发起连接） =====
  ESP_LOGI(TAG, "[SYS] WiFi 初始化（后台连接）...");
  wifiManager.begin();

  // 日志页 SSE 长连接会阻塞 loop()，注册空闲回调让应用任务继续运行
  wifiManager.setStreamIdleHook(streamIdleTask);

  // OTA 先注册（WiFiManager WebServer 可能还没创建，会在首次 startConfigPortal 时注册）
  otaManager.begin(wifiManager.getWebServer());

  s_wifiInitDone = true;  // 提前置位，让 loop() 先跑起来画 UI
  // wifiManager.connect() 将在 loop() 延迟触发，避免阻塞屏幕显示
#else
  ESP_LOGI(TAG, "[SYS] WiFi 已禁用 (ENABLE_WIFI=0)");
#endif

  s_bootMs = millis();
  s_lastDhtMs = 0;
  resetAutoTimers();

  ESP_LOGI(TAG, "[SYS] 预热 %lus，启动阈值 %d，停止阈值 %d",
           (unsigned long)(WARMUP_MS / 1000), PM_ON_THRESHOLD, PM_OFF_THRESHOLD);
  LogCapture::printf("[SYS] 预热 %lus，启动阈值 %d，停止阈值 %d\n",
                     (unsigned long)(WARMUP_MS / 1000), PM_ON_THRESHOLD, PM_OFF_THRESHOLD);
#if ENABLE_WIFI
  ESP_LOGI(TAG, "[SYS] WiFi=%s IP=%s",
           wifiManager.isConnected() ? "已连接" : "未连接",
           wifiManager.isConnected() ? wifiManager.getLocalIP()
                                      : (wifiManager.isAPStarted() ? wifiManager.getConfigSSID() : "-"));
#endif
}

void loop() {
  uint32_t now = millis();

  // ===== 先 drain 传感器串口，任何阻塞操作之前先读 =====
  pmTask();

#if ENABLE_WIFI
  // ===== WiFi 延迟启动：让 UI 先亮起来再开始联网 =====
  if (s_wifiStartPending && (now - s_bootMs) >= s_wifiStartDelayMs) {
    s_wifiStartPending = false;
    ESP_LOGI(TAG, "[SYS] 开始后台 WiFi 连接...");
    LogCapture::printf("[SYS] 开始后台 WiFi 连接...\n");
    bool wifiOk = wifiManager.connect();

    if (wifiManager.getWebServer()) {
      ESP_LOGI(TAG, "[SYS] 注册 OTA 路由");
      otaManager.begin(wifiManager.getWebServer());
    }

    ESP_LOGI(TAG, "[SYS] WiFi=%s IP=%s",
             wifiOk ? "已连接" : (wifiManager.isAPStarted() ? "配网门户" : "未连接"),
             wifiManager.isConnected() ? wifiManager.getLocalIP()
                                        : (wifiManager.isAPStarted() ? wifiManager.getConfigSSID() : "-"));
    LogCapture::printf("[SYS] WiFi=%s IP=%s\n",
                       wifiOk ? "已连接" : (wifiManager.isAPStarted() ? "配网门户" : "未连接"),
                       wifiManager.isConnected() ? wifiManager.getLocalIP()
                                                  : (wifiManager.isAPStarted() ? wifiManager.getConfigSSID() : "-"));
  }

  // WiFi 维护 + OTA 定时检查（必须每次 loop 都调，Captive Portal DNS/WebServer 需要持续处理）
  if (s_wifiInitDone) {
    wifiManager.maintainConnection();
    otaManager.maintain();
  }
#endif

  restTasks(now);

  delay(5);
}