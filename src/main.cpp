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
#include <esp_sntp.h>
#include "WiFiManager.h"
#include "OtaManager.h"
#include "MqttManager.h"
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
WiFiManager wifiManager;          // MqttManager 通过 extern 引用
static OtaManager otaManager;
static MqttManager mqtt;
static bool s_wifiInitDone = false;
static bool s_wifiStartPending = true;   // loop 首次跑起来后再触发 WiFi 连接
static uint32_t s_wifiStartDelayMs = 2000;  // 屏幕先亮 2 秒再开始联网
static volatile bool s_wifiConnectDone = false;  // 首次 WiFi 连接流程已结束
static bool s_wifiConnectOk = false;
static bool s_ntpStarted = false;
static bool s_timeSynced = false;        // 成功对时一次后置位，不再对时
static bool s_nightMode = false;

// WebServer 重建（如长按进配网）后重新挂载 OTA 路由
static void registerOtaRoutes(WebServer* server) {
  otaManager.begin(server);
}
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
static bool s_boosting = false;
static uint32_t s_boostStartMs = 0;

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

// 区间内线性插值，超出区间取端点值
static uint8_t lerpDuty(uint16_t pm, uint16_t pmLo, uint16_t pmHi, uint8_t dutyLo, uint8_t dutyHi) {
  if (pm <= pmLo) return dutyLo;
  if (pm >= pmHi) return dutyHi;
  return (uint8_t)(dutyLo + (uint32_t)(dutyHi - dutyLo) * (pm - pmLo) / (pmHi - pmLo));
}

// <30: 0% ｜ 30~40: 30→40% ｜ 40~75: 50→70% ｜ 75~300: 80→100%
static uint8_t dutyForPm(uint16_t pm) {
  if (pm < DUTY_BAND1_PM_LO) return 0;
  if (pm < DUTY_BAND1_PM_HI) {
    return lerpDuty(pm, DUTY_BAND1_PM_LO, DUTY_BAND1_PM_HI, DUTY_BAND1_DUTY_LO, DUTY_BAND1_DUTY_HI);
  }
  if (pm < DUTY_BAND2_PM_HI) {
    return lerpDuty(pm, DUTY_BAND2_PM_LO, DUTY_BAND2_PM_HI, DUTY_BAND2_DUTY_LO, DUTY_BAND2_DUTY_HI);
  }
  return lerpDuty(pm, DUTY_BAND3_PM_LO, DUTY_BAND3_PM_HI, DUTY_BAND3_DUTY_LO, DUTY_BAND3_DUTY_HI);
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

#if ENABLE_TOUCH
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
#endif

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

  // 预热期：传感器尚未就绪，保持停转
  if (!warmedUp(now)) {
    fanSetDuty(0);
    relayWrite(false);
    s_state = ST_OFF;
    resetAutoTimers();
    return;
  }

  // 获取不到 SY210 数据（超时/无有效帧）：固定 50% 占空比持续通风
  if (!s_sensor.valid() || s_pmCount == 0) {
    // 丢弃掉线前的旧样本，恢复后只用新数据重新计算滑动平均
    s_pmIdx = 0;
    s_pmCount = 0;
    s_pmAvg = 0;
    relayWrite(true);
    fanSetDuty(DUTY_SENSOR_LOST_PCT);
    s_state = ST_ON;
    resetAutoTimers();
    return;
  }

  switch (s_state) {
    case ST_OFF:
      if (s_pmAvg >= PM_ON_THRESHOLD) {
        s_onAccum += dt;
        if (s_onAccum >= PM_START_CONFIRM_MS) {
          relayWrite(true);
          fanSetDuty(FAN_START_BOOST_PCT);
          s_state = ST_ON;
          s_boosting = true;
          s_boostStartMs = now;
          s_offAccum = 0;
          s_onAccum = 0;
          ESP_LOGI(TAG, "[CTRL] 启动，PM=%.0f -> 满速 %u%% 运行 %lus", (float)s_pmAvg,
                   FAN_START_BOOST_PCT, (unsigned long)(FAN_START_BOOST_MS / 1000));
          LogCapture::printf("[CTRL] 启动，PM=%.0f -> 满速 %u%% 运行 %lus\n", (float)s_pmAvg,
                             FAN_START_BOOST_PCT, (unsigned long)(FAN_START_BOOST_MS / 1000));
        }
      } else {
        s_onAccum = 0;
      }
      break;

    case ST_ON:
      // 启动满速阶段：先全力排风，结束后再按阈值分级调速
      if (s_boosting) {
        if ((uint32_t)(now - s_boostStartMs) < FAN_START_BOOST_MS) {
          fanSetDuty(FAN_START_BOOST_PCT);
          break;
        }
        s_boosting = false;
        ESP_LOGI(TAG, "[CTRL] 满速阶段结束，PM=%.0f -> duty=%u%%", (float)s_pmAvg,
                 dutyForPm(s_pmAvg));
        LogCapture::printf("[CTRL] 满速阶段结束，PM=%.0f -> duty=%u%%\n", (float)s_pmAvg,
                           dutyForPm(s_pmAvg));
      }
      fanSetDuty(dutyForPm(s_pmAvg));
      if (s_pmAvg <= PM_OFF_THRESHOLD) {
        s_offAccum += dt;
        if (s_offAccum >= PM_STOP_HOLD_MS) {
          fanSetDuty(0);
          s_state = ST_STOPPING;
          s_boosting = false;
          s_stopMs = now;
          ESP_LOGI(TAG, "[CTRL] 浓度持续偏低，占空比归零，准备断电");
          LogCapture::printf("[CTRL] 浓度持续偏低，占空比归零，准备断电\n");
        }
      } else {
        s_offAccum = 0;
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
    if (s_fault) {
      s_fault = false;
      ESP_LOGI(TAG, "[FAN] 故障已解除");
      LogCapture::printf("[FAN] 故障已解除\n");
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

#if ENABLE_WIFI
// ===== NTP 对时：开机后成功一次即停止 SNTP =====
static void ntpTask() {
  if (s_timeSynced) return;
  if (!wifiManager.isConnected()) return;

  if (!s_ntpStarted) {
    s_ntpStarted = true;
    configTzTime(NTP_TZ, NTP_SERVER1, NTP_SERVER2);
    ESP_LOGI(TAG, "[NTP] 开始对时 %s / %s", NTP_SERVER1, NTP_SERVER2);
    LogCapture::printf("[NTP] 开始对时 %s / %s\n", NTP_SERVER1, NTP_SERVER2);
  }

  struct tm tm;
  if (!getLocalTime(&tm, 0)) return;

  s_timeSynced = true;
  sntp_stop();  // 只对时一次，之后不再同步
  ESP_LOGI(TAG, "[NTP] 对时成功 %04d-%02d-%02d %02d:%02d:%02d，停止后续同步",
           tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
  LogCapture::printf("[NTP] 对时成功 %04d-%02d-%02d %02d:%02d:%02d，停止后续同步\n",
                     tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

// ===== 夜间背光：22:00–07:00 最低亮度，其余时间白天亮度 =====
static void brightnessTask(uint32_t now) {
  static uint32_t lastMs = 0;
  if (now - lastMs < 1000) return;
  lastMs = now;

  struct tm tm;
  if (!s_timeSynced || !getLocalTime(&tm, 0)) return;

  bool night = (tm.tm_hour >= NIGHT_START_HOUR || tm.tm_hour < NIGHT_END_HOUR);
  if (night == s_nightMode) return;

  s_nightMode = night;
  uiSetBacklight(night ? NIGHT_BACKLIGHT_PERCENT : BACKLIGHT_PERCENT);
  ESP_LOGI(TAG, "[UI] %s，背光 %u%%", night ? "夜间模式" : "白天模式",
           night ? NIGHT_BACKLIGHT_PERCENT : BACKLIGHT_PERCENT);
  LogCapture::printf("[UI] %s，背光 %u%%\n", night ? "夜间模式" : "白天模式",
                     night ? NIGHT_BACKLIGHT_PERCENT : BACKLIGHT_PERCENT);
}
#endif

// 除 pmTask 以外的周期任务（loop 与 SSE 空闲回调共用）
static void restTasks(uint32_t now) {
#if ENABLE_WIFI
  ntpTask();
  brightnessTask(now);
#endif
  dhtTask(now);
  fanTick();
#if ENABLE_TOUCH
  touchTask(now);
#endif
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

#if ENABLE_WIFI
// ===== MQTT：完整状态发布 + Home Assistant 自动发现 =====
// retained 发布，HA 重启后也能立即拿到最新值
static const char* const kMqttDeviceJson =
    "\"device\":{\"identifiers\":[\"esp32_pm25\"],\"name\":\"ESP32 PM2.5 Fan\","
    "\"manufacturer\":\"DIY\",\"model\":\"ESP32-C3\"}";

static void mqttPublishDiscovery() {
  char buf[640];

  snprintf(buf, sizeof(buf),
           "{\"name\":\"PM2.5\",\"unique_id\":\"esp32_pm25_pm25\","
           "\"state_topic\":\"esp32_pm25/pm25\",\"unit_of_measurement\":\"µg/m³\","
           "\"device_class\":\"pm25\",\"state_class\":\"measurement\",%s}",
           kMqttDeviceJson);
  mqtt.publish("homeassistant/sensor/esp32_pm25/pm25/config", buf);

  snprintf(buf, sizeof(buf),
           "{\"name\":\"PM2.5 Average\",\"unique_id\":\"esp32_pm25_pm25_avg\","
           "\"state_topic\":\"esp32_pm25/pm25_avg\",\"unit_of_measurement\":\"µg/m³\","
           "\"device_class\":\"pm25\",\"state_class\":\"measurement\",%s}",
           kMqttDeviceJson);
  mqtt.publish("homeassistant/sensor/esp32_pm25/pm25_avg/config", buf);

  snprintf(buf, sizeof(buf),
           "{\"name\":\"Temperature\",\"unique_id\":\"esp32_pm25_temp\","
           "\"state_topic\":\"esp32_pm25/temp\",\"unit_of_measurement\":\"°C\","
           "\"device_class\":\"temperature\",\"state_class\":\"measurement\",%s}",
           kMqttDeviceJson);
  mqtt.publish("homeassistant/sensor/esp32_pm25/temp/config", buf);

  snprintf(buf, sizeof(buf),
           "{\"name\":\"Humidity\",\"unique_id\":\"esp32_pm25_hum\","
           "\"state_topic\":\"esp32_pm25/hum\",\"unit_of_measurement\":\"%%\","
           "\"device_class\":\"humidity\",\"state_class\":\"measurement\",%s}",
           kMqttDeviceJson);
  mqtt.publish("homeassistant/sensor/esp32_pm25/hum/config", buf);

  snprintf(buf, sizeof(buf),
           "{\"name\":\"Fan Duty\",\"unique_id\":\"esp32_pm25_duty\","
           "\"state_topic\":\"esp32_pm25/duty\",\"unit_of_measurement\":\"%%\","
           "\"icon\":\"mdi:fan\",%s}",
           kMqttDeviceJson);
  mqtt.publish("homeassistant/sensor/esp32_pm25/duty/config", buf);

  snprintf(buf, sizeof(buf),
           "{\"name\":\"Fan RPM\",\"unique_id\":\"esp32_pm25_rpm\","
           "\"state_topic\":\"esp32_pm25/rpm\",\"unit_of_measurement\":\"RPM\","
           "\"icon\":\"mdi:fan\",%s}",
           kMqttDeviceJson);
  mqtt.publish("homeassistant/sensor/esp32_pm25/rpm/config", buf);

  snprintf(buf, sizeof(buf),
           "{\"name\":\"Mode\",\"unique_id\":\"esp32_pm25_mode\","
           "\"state_topic\":\"esp32_pm25/mode\",\"icon\":\"mdi:fan-auto\",%s}",
           kMqttDeviceJson);
  mqtt.publish("homeassistant/sensor/esp32_pm25/mode/config", buf);

  snprintf(buf, sizeof(buf),
           "{\"name\":\"12V Relay\",\"unique_id\":\"esp32_pm25_relay\","
           "\"state_topic\":\"esp32_pm25/relay\",\"payload_on\":\"ON\","
           "\"payload_off\":\"OFF\",\"device_class\":\"power\",%s}",
           kMqttDeviceJson);
  mqtt.publish("homeassistant/binary_sensor/esp32_pm25/relay/config", buf);

  snprintf(buf, sizeof(buf),
           "{\"name\":\"Fan Fault\",\"unique_id\":\"esp32_pm25_fault\","
           "\"state_topic\":\"esp32_pm25/fault\",\"payload_on\":\"1\","
           "\"payload_off\":\"0\",\"device_class\":\"problem\",%s}",
           kMqttDeviceJson);
  mqtt.publish("homeassistant/binary_sensor/esp32_pm25/fault/config", buf);
}

static void mqttPublishState() {
  // 传感器数据失效时发布 unavailable，避免 HA 显示掉线前的过期值
  bool pmValid = s_sensor.valid() && s_pmCount > 0;
  if (pmValid) {
    mqtt.publish("esp32_pm25/pm25", (float)s_sensor.pm25(), 0);
    mqtt.publish("esp32_pm25/pm25_avg", (float)s_pmAvg, 0);
  } else {
    mqtt.publish("esp32_pm25/pm25", "unavailable");
    mqtt.publish("esp32_pm25/pm25_avg", "unavailable");
  }
  mqtt.publish("esp32_pm25/temp", s_temp, 1);
  mqtt.publish("esp32_pm25/hum", s_hum, 1);
  mqtt.publish("esp32_pm25/duty", (float)fanDuty(), 0);
  mqtt.publish("esp32_pm25/rpm", (float)fanRpm(), 0);
  mqtt.publish("esp32_pm25/relay", s_relayOn ? "ON" : "OFF");
  mqtt.publish("esp32_pm25/mode", modeText());
  mqtt.publish("esp32_pm25/fault", s_fault ? "1" : "0");
}

// 独立任务驱动 MQTT：同步 connect() 可能阻塞数秒，放到任务里避免卡住风扇控制
static void mqttTask(void* param) {
  bool discoverySent = false;
  uint32_t lastPublishMs = 0;

  for (;;) {
    mqtt.loop();

    if (mqtt.isJustConnected()) discoverySent = false;
    if (!mqtt.isConnected()) {
      discoverySent = false;
    } else {
      uint32_t now = millis();
      if (!discoverySent) {
        mqttPublishDiscovery();
        discoverySent = true;
        lastPublishMs = 0;
      }
      if (lastPublishMs == 0 || (now - lastPublishMs) >= 5000) {
        lastPublishMs = now;
        mqttPublishState();
      }
    }

    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

// 独立任务执行首次 WiFi 扫描/连接：同步扫描与等待可能阻塞数秒，
// 放在任务里可让屏幕、传感器与风扇控制继续运行
static void wifiConnectTask(void*) {
  s_wifiConnectOk = wifiManager.connect();
  __sync_synchronize();
  s_wifiConnectDone = true;
  vTaskDelete(nullptr);
}
#endif

void setup() {
  pinMode(PIN_12V_SW, OUTPUT);
  digitalWrite(PIN_12V_SW, LOW);  // 上电默认 12V 断（安全状态：NMOS 截止）

  Serial.begin(115200);

  // ===== 日志捕获立刻启用，让后续所有日志都可通过 HTTP 查看 =====
  LogCapture::begin();

#if ENABLE_TOUCH
  pinMode(PIN_TOUCH, INPUT);
#endif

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

  // OTA 路由通过 WebServer 钩子注册：无论 WebServer 何时创建/重建都会挂上
  wifiManager.setWebServerHook(registerOtaRoutes);

  // ===== MQTT：broker 配置在 include/config.h =====
  if (MQTT_SERVER[0] != '\0') {
    mqtt.begin(MQTT_SERVER, MQTT_PORT,
               MQTT_USER[0] != '\0' ? MQTT_USER : nullptr,
               MQTT_PASS[0] != '\0' ? MQTT_PASS : nullptr);
    xTaskCreate(mqttTask, "MQTT", 6144, nullptr, 2, nullptr);
    ESP_LOGI(TAG, "[MQTT] 任务已启动");
  } else {
    ESP_LOGW(TAG, "[MQTT] 未配置 MQTT_SERVER（include/config.h），跳过 MQTT");
  }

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
    if (xTaskCreate(wifiConnectTask, "WiFiConn", 8192, nullptr, 1, nullptr) != pdPASS) {
      ESP_LOGW(TAG, "[SYS] WiFi 任务创建失败，退回主循环重连");
      s_wifiConnectDone = true;
    }
  }

  // 首次连接进行中时主循环不碰 WiFi，避免与连接任务并发操作
  if (s_wifiConnectDone) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      ESP_LOGI(TAG, "[SYS] WiFi=%s IP=%s",
               s_wifiConnectOk ? "已连接" : (wifiManager.isAPStarted() ? "配网门户" : "未连接"),
               wifiManager.isConnected() ? wifiManager.getLocalIP()
                                          : (wifiManager.isAPStarted() ? wifiManager.getConfigSSID() : "-"));
      LogCapture::printf("[SYS] WiFi=%s IP=%s\n",
                         s_wifiConnectOk ? "已连接" : (wifiManager.isAPStarted() ? "配网门户" : "未连接"),
                         wifiManager.isConnected() ? wifiManager.getLocalIP()
                                                   : (wifiManager.isAPStarted() ? wifiManager.getConfigSSID() : "-"));
    }

    // WiFi 维护 + OTA 定时检查（必须每次 loop 都调，Captive Portal DNS/WebServer 需要持续处理）
    if (s_wifiInitDone) {
      wifiManager.maintainConnection();
      otaManager.maintain();
    }
  }
#endif

  restTasks(now);

  delay(5);
}