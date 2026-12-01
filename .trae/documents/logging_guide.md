# 日志输出规范

> 适用于本工程（ESP32-C3 / PlatformIO / Arduino 框架）。
> 目标：日志既能从 USB 串口看，也能通过 HTTP 网页实时查看。

## 1. 架构

```
                    ┌──────────────────────────┐
ESP_LOGx 宏 ───────►│ esp_log_set_vprintf hook │──► 串口（USB CDC）
                    └──────────────────────────┘
                               （只转发，不写缓冲区）

Serial.printf ──────────────────────────────────► 串口（USB CDC）

LogCapture::printf ──► 8KB 环形缓冲区 ──► HTTP /logs（JSON 全量）
                                       └─► HTTP /logs/stream（SSE 增量）
```

关键约束：**环形缓冲区无锁**，只允许在 `loop()` 任务上下文读写。

## 2. 三种写法对照

| 写法 | 串口 | HTTP `/logs` |
|------|------|--------------|
| `Serial.printf(...)` | 是 | 否 |
| `ESP_LOGI/W/E(...)` | 是 | 否 |
| `LogCapture::printf(...)` | 否 | 是 |
| 两者都写 | 是 | 是 |

结论：**需要串口和网页都可见时，必须写两行。**

## 3. 按上下文选择写法

### 3.1 loop 任务上下文（推荐双写）

适用：`main.cpp` 的 `*Task()`、`relayWrite()`、`setup()` 末尾，
以及任何从 `loop()` / WebServer handler 直接调用到的代码。

```cpp
static const char* TAG = "FAN";

// 串口
ESP_LOGI(TAG, "[FAN] 转速 %u rpm", rpm);
// 网页
LogCapture::printf("[FAN] 转速 %u rpm\n", rpm);
```

参考实现：[src/main.cpp](../src/main.cpp) 的 `relayWrite()`、`logTask()`。

### 3.2 非 loop 上下文（只能写串口）

适用：WiFi 事件回调、`WiFiManager` / `OtaManager` / 驱动库内部、
其他 FreeRTOS 任务、定时器/中断回调。

```cpp
// 只能这样写
ESP_LOGI(TAG, "[WiFi] 断线重连 第 %d 次", n);

// 禁止：LogCapture::printf(...)  // 会和 loop 竞争缓冲区
```

原因：缓冲区无锁。跨任务写入会导致内容错乱，甚至卡死主循环。

### 3.3 需要在非 loop 上下文里让网页看到

用标志位/队列把事件带回 loop，在 loop 里再 `LogCapture::printf`。
不要直接跨任务写。

## 4. 书写细则

1. 每个源文件开头定义一次 TAG：
   ```cpp
   static const char* TAG = "MAIN";
   ```
2. 日志前缀统一用 `[模块]`，如 `[LOG]` `[CTRL]` `[FAN]` `[RELAY]` `[TOUCH]` `[SYS]`。
3. 写入环形缓冲区的日志**结尾加 `\n`**，网页端按行显示。
4. `ESP_LOGx` 的格式串必须是**字符串字面量**（宏会拼接），不能传变量：
   ```cpp
   const char* fmt = "...%u...";
   ESP_LOGI(TAG, fmt, x);        // 编译错误
   Serial.printf(fmt, x);        // 可以
   LogCapture::printf(fmt, x);   // 可以
   ```
5. 传 `String` 给 `%s` 时用 `.c_str()`。
6. 控制频率：周期性日志建议 >= 1s 一次（参考 `logTask()`），避免刷屏和缓冲区频繁覆盖。
7. 中文使用 UTF-8 编码，不要给源文件加 BOM。

## 5. HTTP 接口

| 接口 | 说明 |
|------|------|
| `GET /logs` | JSON 全量快照：`{"available":N,"dropped":N,"content":"..."}` |
| `GET /logs/stream` | SSE 实时流：首次发历史，之后只发新增内容 |

浏览器直接打开 `http://<设备IP>/logs/stream` 即可；
`http://<设备IP>/` 在 STA 模式下会 302 到 `/logs`。

命令行：

```bash
curl -N http://<设备IP>/logs/stream
```

网页里用 EventSource 接收（`e.data` 已自动拼好换行）：

```html
<pre id="log" style="white-space:pre-wrap"></pre>
<script>
  const el = document.getElementById('log');
  const es = new EventSource('/logs/stream');
  es.addEventListener('log', e => {
    el.textContent += e.data + '\n';
  });
  // 5 分钟服务端主动断流，浏览器会自动重连，无需处理
</script>
```

SSE 输出格式（每条日志占一个 `data:` 行，客户端自动拼接换行）：

```
event: log
data: [FAN TACH] p=0 lv=0 dt=4757ms rpm=0
data: [LOG] PM=25(avg=24) T=20.5 H=60 duty=0 rpm=0 12V=OFF mode=AUTO

: keep-alive
```

注意：`data:` 字段内不能出现真实换行，因此多行日志会用多个 `data:` 行发送，
而不是转义成 `\n` 字符串。若在服务端把换行转义成字面量 `\n`，
浏览器和 curl 里看到的就都是反斜杠而不是换行。

- 无新日志时每 500ms 发一次 `: keep-alive`
- 单次连接最长 5 分钟，之后自动断开（浏览器 EventSource 会自动重连）
- SSE 期间由 `streamIdleTask()` 接管周期任务，设备功能不中断；
  此时长按不会进入配网模式（避免删除正在使用的 WebServer）

## 6. 缓冲区参数

定义在 [include/LogCapture.h](../include/LogCapture.h)：

| 参数 | 默认值 | 说明 |
|------|--------|------|
| `BUFFER_SIZE` | 8 KB | 满了覆盖最老数据 |
| 轮询间隔 | 500 ms | SSE 推送周期 |

可通过 `LogCapture::available()`、`droppedBytes()`、`totalWrites()` 判断状态。

## 7. 排查

| 现象 | 排查方向 |
|------|----------|
| 网页没有任何日志 | 是否只写了 `ESP_LOGx` / `Serial`，没写 `LogCapture::printf` |
| 日志停在某个时刻不动 | 是否有阻塞操作占住 `loop()`；检查 SSE 是否在跑 |
| `dropped` 持续增长 | 缓冲被覆盖，降低日志频率或增大 `BUFFER_SIZE` |
| SSE 只有 `keep-alive` | 没有新日志写入；确认 `logTask()` 在运行 |
| 串口正常但网页乱码 | 日志编码需为 UTF-8；源文件不要带 BOM |
| SSE 里显示字面量 `\n` | 服务端不要转义换行，应按行拆成多个 `data:` 行 |
