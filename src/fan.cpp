#include "fan.h"

#include <esp_timer.h>

#include "LogCapture.h"
#include "config.h"

static const char* TAG = "FAN";

static volatile uint32_t s_pulses = 0;
static volatile uint32_t s_firstEdgeUs = 0;  // 本统计窗口内首个有效边沿
static volatile uint32_t s_lastEdgeUs = 0;   // 最近一个有效边沿（跨窗口保留，用于判断信号是否消失）
static uint32_t s_rpm = 0;
static uint8_t s_duty = 0;
static uint32_t s_lastTickMs = 0;
static uint32_t s_blankStartMs = 0;

// 边沿计数 + 毛刺过滤：与上一个有效边沿间隔小于 FAN_TACH_MIN_GAP_US 的直接丢弃，
// 避免 tach 整形电路在高速档的振铃/重复边沿把转速抬高
static void IRAM_ATTR tachIsr() {
  uint32_t nowUs = (uint32_t)esp_timer_get_time();
  if (s_lastEdgeUs != 0 && (uint32_t)(nowUs - s_lastEdgeUs) < FAN_TACH_MIN_GAP_US) return;
  if (s_firstEdgeUs == 0) s_firstEdgeUs = nowUs;
  s_lastEdgeUs = nowUs;
  s_pulses++;
}

static uint32_t pwmMax() { return (1UL << FAN_PWM_RES) - 1; }

// ======= 诊断完成，切回 ledc PWM =======
#define FAN_DIRECT_GPIO 0

// ======= GPIO21 管脚健康测试：1Hz 慢闪，用 LED(串限流电阻)或万用表观察 =======
// 测完改回 0 恢复风扇逻辑
#define DEBUG_GPIO21_BLINK 0

// GPIO21 自检：区分「管脚本身损坏 / 外部强钳位」与「信号传输问题」
//   in    = 浮空输入读数
//   pu    = 内部上拉读数（正常应=1）
//   pd    = 内部下拉读数（正常应=0）
//   outHi = 输出高电平回读（正常应=1，若=0 说明被外部强下拉或管脚损坏）
//   outLo = 输出低电平回读（正常应=0）
static void gpioSelftest(const char* when) {
#if DEBUG_GPIO21_BLINK
  (void)when;  // 闪烁测试模式下不使用
#else
  detachInterrupt(digitalPinToInterrupt(PIN_FAN_TACH));

  pinMode(PIN_FAN_TACH, INPUT);
  delay(2);
  int inF = digitalRead(PIN_FAN_TACH);

  pinMode(PIN_FAN_TACH, INPUT_PULLUP);
  delay(2);
  int inPU = digitalRead(PIN_FAN_TACH);

  pinMode(PIN_FAN_TACH, INPUT_PULLDOWN);
  delay(2);
  int inPD = digitalRead(PIN_FAN_TACH);

  pinMode(PIN_FAN_TACH, OUTPUT);
  digitalWrite(PIN_FAN_TACH, HIGH);
  delay(2);
  int outHi = digitalRead(PIN_FAN_TACH);

  digitalWrite(PIN_FAN_TACH, LOW);
  delay(2);
  int outLo = digitalRead(PIN_FAN_TACH);

  pinMode(PIN_FAN_TACH, INPUT);
  attachInterrupt(digitalPinToInterrupt(PIN_FAN_TACH), tachIsr, FALLING);

  ESP_LOGI(TAG, "[SELFTEST %s] in=%d pu=%d pd=%d outHi=%d outLo=%d",
           when, inF, inPU, inPD, outHi, outLo);
  LogCapture::printf("[SELFTEST %s] in=%d pu=%d pd=%d outHi=%d outLo=%d\n",
                     when, inF, inPU, inPD, outHi, outLo);
#endif
}

#if DEBUG_GPIO21_BLINK
// 通用管脚回读测试：pu=内部上拉读数, outHi=输出高回读, outLo=输出低回读
static void testPinReadback(int pin, const char* name) {
  pinMode(pin, INPUT_PULLUP);
  delay(3);
  int pu = digitalRead(pin);
  pinMode(pin, OUTPUT);
  digitalWrite(pin, HIGH);
  delay(3);
  int hi = digitalRead(pin);
  digitalWrite(pin, LOW);
  delay(3);
  int lo = digitalRead(pin);
  pinMode(pin, INPUT);
  ESP_LOGI(TAG, "[PINTEST] %s(GPIO%d) pu=%d outHi=%d outLo=%d", name, pin, pu, hi, lo);
  LogCapture::printf("[PINTEST] %s(GPIO%d) pu=%d outHi=%d outLo=%d\n", name, pin, pu, hi, lo);
}
#endif

void fanInit() {
#if DEBUG_GPIO21_BLINK
  // 对照测试：GPIO20 已知正常，GPIO9/10 备用，GPIO21 待测
  testPinReadback(20, "FAN_PWM");
  testPinReadback(21, "TACH21");
  testPinReadback(9,  "BOOT9");
  testPinReadback(10, "TOUCH");
  pinMode(21, OUTPUT);
  pinMode(9, OUTPUT);
  digitalWrite(21, LOW);
  digitalWrite(9, LOW);
  ESP_LOGI(TAG, "[TEST] 之后 GPIO21 与 GPIO9 同步 1Hz 闪烁（LED 串 220~1k）");
  LogCapture::printf("[TEST] 之后 GPIO21 与 GPIO9 同步 1Hz 闪烁\n");
  return;
#else
  // 硬件：+12V--R5(10K)--+--FAN_TACH--R1(10K)--GND
  //       Q4(SI2300) Gate->FAN_TACH  Source->GND  Drain->GPIO21，R10(10K)->3V3
  gpioSelftest("BOOT");

#if FAN_DIRECT_GPIO
  pinMode(PIN_FAN_PWM, OUTPUT);
  digitalWrite(PIN_FAN_PWM, LOW);
#else
  ledcSetup(FAN_PWM_CHANNEL, FAN_PWM_FREQ, FAN_PWM_RES);
  ledcAttachPin(PIN_FAN_PWM, FAN_PWM_CHANNEL);
  fanSetDuty(0);
  ESP_LOGI(TAG, "[FAN] PWM GPIO%d @ %dHz/%dbit invert=%d",
           PIN_FAN_PWM, FAN_PWM_FREQ, FAN_PWM_RES, FAN_PWM_INVERT);
  LogCapture::printf("[FAN] PWM GPIO%d @ %dHz/%dbit invert=%d\n",
                     PIN_FAN_PWM, FAN_PWM_FREQ, FAN_PWM_RES, FAN_PWM_INVERT);
#endif
  s_lastTickMs = millis();
#endif  // DEBUG_GPIO21_BLINK
}

void fanSetDuty(uint8_t percent) {
  if (percent > 100) percent = 100;
  // 电机从静止启动瞬间会产生大量噪声脉冲，先丢弃并重新计时
  if (s_duty == 0 && percent > 0) {
    noInterrupts();
    s_pulses = 0;
    s_firstEdgeUs = 0;
    s_lastEdgeUs = 0;
    interrupts();
    s_rpm = 0;
    s_blankStartMs = millis();
  }
  s_duty = percent;

#if FAN_DIRECT_GPIO
  bool shouldHigh = (percent >= 50);
  digitalWrite(PIN_FAN_PWM, shouldHigh ? HIGH : LOW);
#else
  uint32_t maxd = pwmMax();
  uint32_t level = maxd * percent / 100;
#if FAN_PWM_INVERT
  level = maxd - level;
#endif
  ledcWrite(FAN_PWM_CHANNEL, level);
#endif
}

uint8_t fanDuty() { return s_duty; }

uint16_t fanRpm() { return s_rpm; }

void fanTick() {
#if DEBUG_GPIO21_BLINK
  static uint32_t lastMs = 0;
  static int lvl = 0;
  uint32_t nowMs = millis();
  if (nowMs - lastMs >= 1000) {
    lastMs = nowMs;
    lvl = !lvl;
    digitalWrite(21, lvl ? HIGH : LOW);
    digitalWrite(9, lvl ? HIGH : LOW);
    int rb21 = digitalRead(21);
    int rb9 = digitalRead(9);
    ESP_LOGI(TAG, "[TEST] GPIO21/9 -> %s 回读21=%d 回读9=%d",
             lvl ? "HIGH" : "LOW", rb21, rb9);
    LogCapture::printf("[TEST] GPIO21/9 -> %s 回读21=%d 回读9=%d\n",
                       lvl ? "HIGH" : "LOW", rb21, rb9);
  }
  return;
#else
  uint32_t now = millis();

  // 启动屏蔽期：持续清空脉冲并保持 0 转，避免噪声被计入首秒
  if ((uint32_t)(now - s_blankStartMs) < FAN_TACH_BLANK_MS) {
    noInterrupts();
    s_pulses = 0;
    s_firstEdgeUs = 0;
    s_lastEdgeUs = 0;
    interrupts();
    s_rpm = 0;
    s_lastTickMs = now;
    return;
  }

  uint32_t dt = now - s_lastTickMs;
  if (dt < 1000) return;

  noInterrupts();
  uint32_t pulses = s_pulses;
  uint32_t firstEdgeUs = s_firstEdgeUs;
  uint32_t lastEdgeUs = s_lastEdgeUs;
  s_pulses = 0;
  s_firstEdgeUs = 0;
  interrupts();
  s_lastTickMs = now;

  // 窗口计数法：1s 内有效边沿数（受窗口边界影响，误差 ±1 个边沿）
  uint32_t winRpm = (uint32_t)((uint64_t)pulses * 60000ULL / ((uint64_t)dt * FAN_PULSE_PER_REV));

  // 周期法：窗口内首末边沿跨度的平均值换算转速，平滑抖动且与窗口边界无关
  uint32_t edgeRpm = 0;
  uint32_t avgPeriodUs = 0;
  bool edgeFresh = (lastEdgeUs != 0) &&
                   ((uint32_t)((uint32_t)esp_timer_get_time() - lastEdgeUs) < FAN_TACH_STALE_MS * 1000UL);
  if (edgeFresh && pulses >= 2 && firstEdgeUs != 0 && (int32_t)(lastEdgeUs - firstEdgeUs) > 0) {
    avgPeriodUs = (lastEdgeUs - firstEdgeUs) / (pulses - 1);
    uint64_t rpm64 = 60000000ULL / ((uint64_t)avgPeriodUs * FAN_PULSE_PER_REV);
    edgeRpm = (rpm64 > 60000ULL) ? 60000UL : (uint32_t)rpm64;
  } else if (edgeFresh) {
    edgeRpm = winRpm;
  }

  s_rpm = edgeFresh ? edgeRpm : 0;

  ESP_LOGI(TAG, "[FAN TACH] p=%lu dt=%lums per=%luus rpm=%u (win=%u)",
           (unsigned long)pulses, (unsigned long)dt, (unsigned long)avgPeriodUs,
           s_rpm, winRpm);
  LogCapture::printf("[FAN TACH] p=%lu dt=%lums per=%luus rpm=%u (win=%u)\n",
                     (unsigned long)pulses, (unsigned long)dt, (unsigned long)avgPeriodUs,
                     s_rpm, winRpm);
#endif
}
