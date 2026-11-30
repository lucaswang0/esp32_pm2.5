#include "fan.h"

#include "LogCapture.h"
#include "config.h"

static const char* TAG = "FAN";

static volatile uint32_t s_pulses = 0;
static uint16_t s_rpm = 0;
static uint8_t s_duty = 0;
static uint32_t s_lastTickMs = 0;

static void IRAM_ATTR tachIsr() { s_pulses++; }

static uint32_t pwmMax() { return (1UL << FAN_PWM_RES) - 1; }

// ======= 诊断完成，切回 ledc PWM =======
#define FAN_DIRECT_GPIO 0

void fanInit() {
  // ⚠️ 硬件已改成 R1=47KΩ(TACH→GPIO21) + R2=22KΩ(GPIO21→GND) 分压
  //    拆掉了原来 TACH→3V3 的 10KΩ 上拉，所以内部也不加，R2 自然下拉
  pinMode(PIN_FAN_TACH, INPUT);
  ESP_LOGI(TAG, "[FAN TACH] 初始电平=%d", digitalRead(PIN_FAN_TACH));
  LogCapture::printf("[FAN TACH] 初始电平=%d\n", digitalRead(PIN_FAN_TACH));

  // 分压后：开漏导通 → TACH=0 → GPIO21≈0V (LOW) → 下降沿
  attachInterrupt(digitalPinToInterrupt(PIN_FAN_TACH), tachIsr, FALLING);
  ESP_LOGI(TAG, "[FAN TACH] 中断已挂载 PIN=%d mode=FALLING", PIN_FAN_TACH);
  LogCapture::printf("[FAN TACH] 中断已挂载 PIN=%d mode=FALLING\n", PIN_FAN_TACH);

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
}

void fanSetDuty(uint8_t percent) {
  if (percent > 100) percent = 100;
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
  uint32_t now = millis();
  uint32_t dt = now - s_lastTickMs;
  if (dt < 1000) return;

  noInterrupts();
  uint32_t pulses = s_pulses;
  s_pulses = 0;
  interrupts();

  // RPM = 脉冲数 × 60秒 × 1000ms / (dt(ms) × 每转脉冲数)
  s_rpm = (uint16_t)((uint64_t)pulses * 60000ULL / (dt * FAN_PULSE_PER_REV));
  s_lastTickMs = now;

  int lv = digitalRead(PIN_FAN_TACH);
  ESP_LOGI(TAG, "[FAN TACH] p=%lu lv=%d dt=%lums rpm=%u",
           (unsigned long)pulses, lv, (unsigned long)dt, s_rpm);
  LogCapture::printf("[FAN TACH] p=%lu lv=%d dt=%lums rpm=%u\n",
                     (unsigned long)pulses, lv, (unsigned long)dt, s_rpm);
}
