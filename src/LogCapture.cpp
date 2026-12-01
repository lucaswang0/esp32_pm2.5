#include "LogCapture.h"
#include "config.h"
#include <esp_log.h>
#include <stdarg.h>
#include <string.h>

// ===== 静态成员 =====
char        LogCapture::s_buf[LogCapture::BUFFER_SIZE];
size_t      LogCapture::s_head      = 0;
size_t      LogCapture::s_count     = 0;
uint32_t    LogCapture::s_dropped    = 0;
uint32_t    LogCapture::s_writes     = 0;
uint32_t    LogCapture::s_total      = 0;
int (*LogCapture::s_originalVprintf)(const char*, va_list) = nullptr;

// ===== ESP-IDF vprintf hook =====
// 只转发到原始 vprintf 保证 USB CDC / UART 串口正常。
// **不碰环形缓冲区** — 这个 hook 可能在 WiFi/I2S 等其他 FreeRTOS 任务触发，
// 绝对不能和 loop 任务争用同一个 buffer，否则 portMUX 会死锁。
int LogCapture::s_idfVprintf(const char* fmt, va_list ap) {
    if (s_originalVprintf) {
        return s_originalVprintf(fmt, ap);
    }
    return 0;
}

// ===== 公开 API =====

void LogCapture::begin() {
    // hook ESP-IDF 日志层 — 只是转发原始 vprintf，保证 ESP_LOGI/W/E 正常输出到串口
    // 注意：这个 hook 不写 buffer，buffer 写入完全由应用层 LogCapture::printf 负责
    s_originalVprintf = esp_log_set_vprintf(s_idfVprintf);

    Serial.println();
    Serial.println("=== ESP32-C3 PM2.5 自动调速风扇 ===");
    Serial.printf("=== 固件版本: %s ===\n", FIRMWARE_VERSION);

    // 第一条标记 — 在 loop 任务里写，安全
    writePlain("=== 日志捕获已启用 (hook=", 25);
    writePlain(s_originalVprintf ? "ON" : "OFF", 2);
    writePlain(" ring=4KB) ===\n", 15);
    s_writes++;
}

void LogCapture::append(const char* data, size_t len) {
    if (!data || len == 0) return;
    writePlain(data, len);
    s_writes++;
}

void LogCapture::printf(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (n < 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)(sizeof(buf) - 1);

    writePlain(buf, (size_t)n);
    s_writes++;
}

size_t LogCapture::available() {
    return s_count;
}

uint32_t LogCapture::droppedBytes() {
    return s_dropped;
}

uint32_t LogCapture::totalWrites() {
    return s_writes;
}

uint32_t LogCapture::seqNow() {
    return s_total;
}

String LogCapture::snapshotSince(uint32_t& seq) {
    String out;
    uint32_t total = s_total;
    uint32_t oldest = total - (uint32_t)s_count;

    // 客户端超前（刚重启/清空）→ 从最新开始；落后太多 → 截到最老可用位置
    if ((int32_t)(seq - total) > 0) seq = total;
    if ((int32_t)(seq - oldest) < 0) seq = oldest;

    size_t offset = (size_t)(total - seq);
    if (offset == 0) return out;

    out.reserve(offset);
    size_t start = (s_head + BUFFER_SIZE - offset) % BUFFER_SIZE;
    if (start + offset <= BUFFER_SIZE) {
        out.concat(s_buf + start, offset);
    } else {
        size_t tail = BUFFER_SIZE - start;
        out.concat(s_buf + start, tail);
        out.concat(s_buf, offset - tail);
    }
    seq = total;
    return out;
}

void LogCapture::clear() {
    s_head = 0;
    s_count = 0;
    s_dropped = 0;
    s_total = 0;
}

String LogCapture::snapshot() {
    String out;
    out.reserve(s_count);
    if (s_count > 0) {
        size_t start = (s_head + BUFFER_SIZE - s_count) % BUFFER_SIZE;
        if (start + s_count <= BUFFER_SIZE) {
            out.concat(s_buf + start, s_count);
        } else {
            size_t tail = BUFFER_SIZE - start;
            out.concat(s_buf + start, tail);
            out.concat(s_buf, s_count - tail);
        }
    }
    return out;
}

void LogCapture::writePlain(const char* data, size_t len) {
    if (len == 0) return;

    if (len > BUFFER_SIZE) {
        size_t skip = len - BUFFER_SIZE;
        data += skip;
        len = BUFFER_SIZE;
        s_dropped += (uint32_t)skip;
        s_total += (uint32_t)skip;
    }

    for (size_t i = 0; i < len; i++) {
        s_buf[s_head] = data[i];
        s_head = (s_head + 1) % BUFFER_SIZE;
    }
    s_total += (uint32_t)len;

    if (s_count + len > BUFFER_SIZE) {
        size_t overflow = (s_count + len) - BUFFER_SIZE;
        s_count = BUFFER_SIZE;
        s_dropped += (uint32_t)overflow;
    } else {
        s_count += len;
    }
}
