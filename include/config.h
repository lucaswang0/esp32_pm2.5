#pragma once

// ===== ST7735S 128x128（LovyanGFX）=====
#define PIN_TFT_SCLK 4
#define PIN_TFT_MOSI 3
#define PIN_TFT_CS   0
#define PIN_TFT_DC   1
#define PIN_TFT_RST  2
#define PIN_TFT_BL   5

#define TFT_WIDTH_PX   128
#define TFT_HEIGHT_PX  128
#define TFT_MEM_WIDTH  128   // ST7735S 控制器 GRAM 尺寸
#define TFT_MEM_HEIGHT 160
// 显存偏移：画面整体偏移/边缘残缺时改为 2 / 1（或 0 / 0）再试
#define TFT_COL_OFFSET 0
#define TFT_ROW_OFFSET 0
// 取值`0` 到`3` ，对应 0°、90°、180°、270°，每加 1 顺时针旋转 90°，同时宽高会互换
#define TFT_ROTATION   0
#define TFT_INVERT     0     // 颜色反相时改为 1
#define TFT_SPI_HZ     40000000

// 背光（LEDC 通道 1，风扇占用通道 0）
#define BACKLIGHT_CHANNEL 1
#define BACKLIGHT_PERCENT 80          // 白天亮度（%）

// 夜间背光：22:00–次日 07:00 调到最低可读亮度（NIGHT_START_HOUR > NIGHT_END_HOUR）
#define NIGHT_BACKLIGHT_PERCENT 5     // 夜间最低可读亮度（%）
#define NIGHT_START_HOUR 22           // 夜间开始（含）
#define NIGHT_END_HOUR   7            // 夜间结束（不含）

// ===== NTP 对时（开机后成功一次即停止）=====
#define NTP_SERVER1 "ntp.aliyun.com"
#define NTP_SERVER2 "pool.ntp.org"
#define NTP_TZ      "CST-8"           // 中国标准时间 UTC+8

// ===== 传感器 =====
#define PIN_SY210_RX 6
#define PIN_DHT11    7
#define PIN_TOUCH    10

#define SY210_BAUD        9600
#define SY210_TIMEOUT_MS  20000  // 超过该时间无有效帧视为数据失效
#define SY210_DEBUG_RAW   0      // 1 = 打印每帧原始字节

// 触摸开关（TTP223 类模块，输出数字电平，三档时间窗口）
// < 300ms 短按 → AUTO↔MANUAL_FULL
// 500~3000ms 中按 → MANUAL_FULL↔MANUAL_STOP
// >= 3000ms 长按 → 进入配网/OTA 门户
#define ENABLE_TOUCH       0     // 0 = 禁用触摸（GPIO10 让给 TACH），1 = 启用
#define TOUCH_ACTIVE_LEVEL 1
#define TOUCH_DEBOUNCE_MS    50
#define TOUCH_SHORT_MAX_MS   300
#define TOUCH_MID_MIN_MS     500
#define TOUCH_LONG_MS        3000

// ===== WiFi =====
#define ENABLE_WIFI 1          // 0 = 禁用 WiFi / OTA / 配网门户（省电省资源）
                               // 1 = 启用 STA 连接 + AP 配网 + OTA
#define WIFI_TX_POWER_RAW 44   // 11.0 dBm

// ===== MQTT =====
// broker 地址：可填 IP 或 xxx.local（.local 通过局域网 mDNS 解析）
// 留空 MQTT_SERVER 则不启用 MQTT
#define MQTT_SERVER  "192.168.22.88"          // 例: "192.168.1.10" 或 "mqtt.local"
#define MQTT_PORT    1883
#define MQTT_USER    "admin"          // 留空 = 匿名连接W
#define MQTT_PASS    "lwei2HRTINQz"

// ===== OTA =====
#define FIRMWARE_VERSION  "2026.12.14"
// GitHub Pages version.json
#define OTA_CHECK_URL     "https://pm.covid.dynv6.net/firmware/version.json"

// ===== 执行器 =====
// 两张关键原理图（2026-11-28 确认）：
//
// GPIO20 → 220Ω → Q2(SI2300) Gate, Source→GND, Drain→FAN_PWM
//   GPIO20 HIGH → NMOS 导通 → FAN_PWM=LOW → 4线风扇低有效 PWM → 全速
//   GPIO20 LOW  → NMOS 截止 → FAN_PWM=HIGH → 停转
//   → INVERT=0，duty 100%→ledcWrite(maxd)=HIGH=全速 ✅
//
// GPIO8 → 10KΩ → Q1(SI2300) Gate, Source→GND, Drain→风扇负极（12V 开关）
//   GPIO8 HIGH → NMOS 导通 → 风扇负极接 GND → 12V 通（需确认分压够不够）
//   GPIO8 LOW  → NMOS 截止 → 风扇负极悬空 → 12V 断
//   → relayWrite(on) = digitalWrite(8, HIGH) = 12V 开
//
// TACH：Q4(SI2300) Gate→FAN_TACH, Source→GND, Drain→GPIO（R10 10K 上拉到 3V3）
//   ⚠️ 12V 一上电 Q4 就导通，会把该脚拉到 0V。因此该脚绝不能是 C3 的启动绑带脚
//      （C3 绑带脚 = GPIO2/8/9），否则上电时被拉低 → 进下载模式 / VDD_SPI 1.8V → 不启动。
//      GPIO10 是非绑带脚，安全；GPIO9 已废弃，GPIO21 在旧板上输入损坏。
#define PIN_12V_SW   8
#define PIN_FAN_PWM  20
#define PIN_FAN_TACH 10

#define FAN_PWM_CHANNEL 0
#define FAN_PWM_FREQ    25000
#define FAN_PWM_RES     10
#define FAN_PWM_INVERT  1     // 实测确认：PWM=HIGH（悬空）→ 全速；PWM=LOW（接地）→ 低速
                              // 所以要全速 → NMOS 截止 → GPIO20=LOW → ledcWrite(0)
                              //          停转 → NMOS 导通 → GPIO20=HIGH → ledcWrite(maxd)
                              // INVERT=1 将 duty 100%→0, duty 0%→maxd，正好匹配
#define FAN_PULSE_PER_REV 2   // 4 线风扇典型 2 脉冲/转（PV123812DSPF01 额定 2850RPM）
#define FAN_TACH_BLANK_MS 1500 // 从 0 档启动后屏蔽 TACH 的时间，避开电机启动瞬间的噪声脉冲
#define FAN_TACH_MIN_GAP_US 1500 // 小于该间隔的边沿视为毛刺丢弃（2850RPM 时边沿间隔约 10.5ms，实测高速档有 ~0.4ms 重复边沿）
#define FAN_TACH_STALE_MS 1000  // 超过该时间没有新边沿则转速归零

// ===== 控制参数（羽粉场景分级）=====
// <30         : 0%      停转
// 30~40       : 30~40%  低速；≥35 才启动，已运行可维持到 30
// 40~75       : 50~70%  中速排风
// >75         : 80~100% 全速
// 回差：启动 35 / 停机 30，拉开 5 μg/m³
#define PM_ON_THRESHOLD      35    // μg/m³，≥该值持续确认后启动
#define PM_OFF_THRESHOLD     30    // μg/m³，≤该值持续保持后停机
#define PM_START_CONFIRM_MS  5000 // 达到启动阈值需连续保持时间（5s）
#define PM_STOP_HOLD_MS      60000 // 低于停止阈值持续多久才降档停机（60s）
#define PM_SAMPLE_AVG        5     // 滑动平均点数

#define DUTY_MIN_PCT   30    // 最低档（4 线风扇低于约 30% 会停转）
#define DUTY_MAX_PCT   100
#define DUTY_SENSOR_LOST_PCT 50  // 获取不到 SY210 数据时固定占空比（%）
#define DUTY_MAP_HI_PM 300   // 达到该浓度输出 100%

// 分级占空比（区间内线性插值）
#define DUTY_BAND1_PM_LO    30
#define DUTY_BAND1_PM_HI    40
#define DUTY_BAND1_DUTY_LO  30
#define DUTY_BAND1_DUTY_HI  40
#define DUTY_BAND2_PM_LO    40
#define DUTY_BAND2_PM_HI    75
#define DUTY_BAND2_DUTY_LO  50
#define DUTY_BAND2_DUTY_HI  70
#define DUTY_BAND3_PM_LO    75
#define DUTY_BAND3_PM_HI    DUTY_MAP_HI_PM
#define DUTY_BAND3_DUTY_LO  80
#define DUTY_BAND3_DUTY_HI  DUTY_MAX_PCT

#define WARMUP_MS             60000 // SY210 上电预热
#define RELAY_OFF_DELAY_MS    3000  // 占空比归零后延时再断 12V

// 启动满速阶段：满足启动条件后先满速运行一段时间，再切回阈值分级调速
#define FAN_START_BOOST_MS    60000 // 满速运行时长
#define FAN_START_BOOST_PCT   100   // 满速阶段占空比（%）

#define FAN_FAULT_DUTY_PCT  50    // 指令占空比达到该值
#define FAN_FAULT_MS        10000 // 且持续无转速，判定故障
