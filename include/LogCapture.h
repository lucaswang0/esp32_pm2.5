#pragma once

#include <Arduino.h>

// 日志环形缓冲区
//
// 设计原则：**所有 buffer 读写只发生在 loop 任务上下文 → 零锁、零死锁**
//   - LogCapture::printf / append — 由应用层主动调用（logTask, relayWrite, touchTask 等，全在 loop）
//   - LogCapture::snapshot / available / droppedBytes — 由 WebServer handler 调用（handleClient 在 loop）
//   - esp_log_set_vprintf hook — 只转发到原始 vprintf 保证串口正常，**不碰 buffer**
//
// 这样完全避开了 FreeRTOS 多任务抢占导致的 portMUX 死锁问题。
class LogCapture {
public:
    static constexpr size_t BUFFER_SIZE = 4 * 1024;

    static void begin();
    static void append(const char* data, size_t len);
    static void printf(const char* fmt, ...);

    static String snapshot();
    // 增量读取：返回 seq 之后的新内容，并把 seq 更新到最新
    static String snapshotSince(uint32_t& seq);
    // 当前绝对写入序号（累计写入字节数）
    static uint32_t seqNow();
    static size_t available();
    static void clear();
    static uint32_t droppedBytes();
    static uint32_t totalWrites();

private:
    static int s_idfVprintf(const char* fmt, va_list ap);  // 只转发到原始 vprintf
    static int (*s_originalVprintf)(const char*, va_list);

    static char s_buf[BUFFER_SIZE];
    static size_t s_head;
    static size_t s_count;
    static uint32_t s_dropped;
    static uint32_t s_writes;
    static uint32_t s_total;   // 累计写入字节数（单调递增，用于增量读取）

    // 所有读写都在 loop 任务，不需要锁
    static void writePlain(const char* data, size_t len);
};
