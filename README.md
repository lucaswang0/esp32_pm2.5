# ESP32-C3 灰尘浓度自动调速风扇

基于 ESP32-C3 Super Mini 的 PM2.5 自动调速风扇：SY210 激光粉尘传感器采集浓度，DHT11 采集温湿度，ST7735S 屏幕显示状态，自动控制 12V 风扇转速并在空气达标后断电。支持 WiFi 配网、自动在线升级（GitHub Pages OTA）。

## 功能

- PM2.5 浓度滑动平均（5 点），avg ≥ 35 μg/m³ 持续 5s 后启动风扇
- 启动后先满速（100%）运行 60s 排风，之后才按阈值分级调速（`FAN_START_BOOST_MS`），满速阶段不累计停机时间
- 三段式占空比分级（区间内线性插值）：< 30 停转｜30~40 → 30%~40%（≥ 35 才启动，已运行可维持到 30）｜40~75 → 50%~70%｜75~300 → 80%~100%
- 低于 30 μg/m³ 并持续 60s 后先停转、再断 12V
- 开机预热 60s，预热期内停机；预热后获取不到 SY210 数据（超过 30s 无有效帧）时固定 50% 占空比通风，同时清空滑动平均，恢复后只用新数据重新累计
- MQTT 状态上报（Home Assistant 自动发现）；传感器失效时 `pm25` / `pm25_avg` 发布 `unavailable`，避免显示掉线前的过期值
- 触摸按键三档触发（见下方"操作"）
- 风扇堵转检测（占空比高但无转速）：仅串口日志 + MQTT `fault` 上报，屏幕不再闪烁 "FAN ERR"；故障条件消失后自动清除
- 风扇从静止启动后屏蔽 TACH 噪声脉冲约 1.5s（`FAN_TACH_BLANK_MS`），避免启动瞬间误报 60000 转
- 测速抗干扰：ISR 丢弃间隔 < 1.5ms（`FAN_TACH_MIN_GAP_US`）的重复边沿，转速按窗口内首末边沿平均周期换算（100% 占空比实测 ≈2800 RPM，与额定 2850 RPM 一致；修前因重复边沿被读成 ≈5500 RPM）
- 开机 NTP 对时（`ntp.aliyun.com` / `pool.ntp.org`，UTC+8），成功一次后停止后续同步
- 夜间自动调光：22:00–07:00 背光降至 5%，白天恢复 80%
- WiFi 自动连接（多凭据 + RSSI 排序）、Captive Portal 配网、断线退避重连
  - 首次扫描/连接在独立任务中执行，断线重连为非阻塞状态机，联网过程不阻塞主循环，屏幕、传感器与风扇控制持续运行
  - 开机不再等待 USB 串口（原 2 秒），上电即初始化屏幕
- **自动 OTA 升级**：开机 30s 后检查 GitHub Pages version.json，每 12 小时再查一次
- **手动 OTA 升级**：
  - 长按 3s 进配网门户 → 手机浏览器访问设备 IP → 上传固件
  - 正常运行时直接 POST 固件到 `/update`（见下方命令）
- 串口每秒输出运行状态（PM / T / H / 风扇 / WiFi / 固件版本）

## 硬件接线

引脚定义见 [config.h](include/config.h)。

| 功能 | GPIO | 说明 |
| --- | --- | --- |
| TFT SCLK / MOSI / CS / DC / RST / BL | 4 / 3 / 0 / 1 / 2 / 5 | ST7735S 128x128，SPI 40MHz |
| SY210 UART RX | 6 | 9600 8N1，帧头 `0x42 0x4D` |
| DHT11 数据 | 7 | 单总线 |
| 12V 继电器 | 8 | 高电平导通 → 12V 开（NMOS 低边） |
| 风扇 PWM | 20 | 经 NMOS 低边驱动，逻辑反相（duty 100% = 全速） |
| 风扇测速 | 21 → 10 | 设计为 GPIO21（开漏，R10 10K 上拉到 3.3V）；当前固件改用 GPIO10，见下方说明 |
| 触摸输入（可选） | 10 | TTP223，高电平有效；`ENABLE_TOUCH=0` 默认关闭，与测速共用 |

> GPIO20/21 默认是 UART0，PWM 占用 GPIO20，调试输出改走 USB CDC（`ARDUINO_USB_CDC_ON_BOOT=1`）。
>
> 测速脚不可用 GPIO2/8/9（ESP32-C3 启动绑带脚）：12V 上电时 Q4 导通会将该脚拉低，导致无法启动。
>
> **测速与触摸的取舍**：硬件设计原定 TACH 接 GPIO21，但本机 GPIO21 输入损坏，固件改用 GPIO10（非启动绑带脚）并置 `ENABLE_TOUCH=0` 释放该脚。硬件完好的板子可改回 `PIN_FAN_TACH 21` 并置 `ENABLE_TOUCH 1`，同时恢复触摸功能。

## 操作（触摸按键）

> 默认 `ENABLE_TOUCH=0`（GPIO10 被风扇测速占用），触摸操作不生效。硬件完好、GPIO10 可用的板子置 `ENABLE_TOUCH=1` 并改回 `PIN_FAN_TACH 21` 即可启用。

| 动作 | 时长 | 效果 |
| --- | --- | --- |
| 短按 | < 300ms | AUTO ↔ 手动全速 |
| 中按 | 500ms ~ 3s | 手动全速 ↔ 手动停机 |
| 长按 | ≥ 3s | 进入配网门户（AP 模式，SSID `esp32-xxxx`） |

进入配网门户后，手机连 `esp32-xxxx` → 浏览器自动弹出配置页 → 填写 Wi-Fi SSID/密码 → 保存 → 设备重启联网。

**URL 路由说明**：

| 路径 | 正常运行时（STA） | 配网门户（AP） |
| --- | --- | --- |
| `/` | 302 跳到 `/logs` | 配网 + 手动 OTA 页面 |
| `/logs` | 日志实时流（SSE） | 不可用 |
| `/version` | 返回 `FIRMWARE_VERSION` | 同左 |
| `/update` | 手动 OTA 固件上传 | 同左 |

联网后设备 IP 可在路由器或串口日志中查看。

## 构建与烧录

依赖：PlatformIO Core 或 VS Code PlatformIO IDE。

本机 C 盘空间不足时，构建产物和库目录指向 D 盘（用环境变量，不写死路径）：

```powershell
$env:PLATFORMIO_CORE_DIR    = "D:\pio_core"
$env:PLATFORMIO_BUILD_DIR   = "D:\pio_build\esp32_pm2.5\build"
$env:PLATFORMIO_LIBDEPS_DIR = "D:\pio_build\esp32_pm2.5\libdeps"
pio run -t upload
```

串口监视：

```powershell
pio device monitor
```

默认端口 `COM4`、波特率 115200，可在 [platformio.ini](platformio.ini) 中修改。

### 首次烧录（含分区表变更）

分区表为双 OTA 布局（`ota_0` + `ota_1` 各 1.9MB），并包含 OTA 必需的状态分区 **`otadata`**（`0xE000`，8KB）。

> ⚠️ 分区表里缺少 `otadata` 时，手动/自动 OTA 会在上传完成后报 `Could Not Activate The Firmware`。
> 分区表无法通过 OTA 自身修改，从旧分区表升级时必须用 USB 串口烧录一次：

```powershell
pio run -t upload
```

如需彻底重置（清空 Wi-Fi 凭据等），先执行 `pio run -t erase`。完成这一次串口烧录后，后续升级即可完全走 `/update` 在线完成。

## 控制参数

主要阈值、PWM 范围、预热时间等集中在 [config.h](include/config.h)：

- `PM_ON_THRESHOLD` / `PM_OFF_THRESHOLD`：启动 / 停止浓度阈值（μg/m³）
- `PM_START_CONFIRM_MS` / `PM_STOP_HOLD_MS`：启动确认与停机保持时间
- `DUTY_BAND1/2/3_PM_LO/HI` 与 `DUTY_BAND1/2/3_DUTY_LO/HI`：三段式占空比分级（区间内线性插值）
- `DUTY_SENSOR_LOST_PCT`：获取不到 SY210 数据时的固定占空比
- `SY210_TIMEOUT_MS`：无有效帧超时（默认 30s），超时后视为传感器失效
- `WARMUP_MS`：传感器上电预热时间
- `BACKLIGHT_PERCENT` / `NIGHT_BACKLIGHT_PERCENT`：白天 / 夜间背光亮度（%）
- `NIGHT_START_HOUR` / `NIGHT_END_HOUR`：夜间调光时段（默认 22:00–07:00）
- `NTP_SERVER1` / `NTP_SERVER2` / `NTP_TZ`：NTP 服务器与时区
- `FIRMWARE_VERSION`：固件版本号（日期格式 YYYY.MM.DD，OTA 自动对比用，**必须严格递增**）
- `OTA_CHECK_URL`：GitHub Pages version.json 地址（若 Pages 配置了 CNAME，必须写 CNAME 域名）

## OTA 升级

### 自动（推荐）

设备联网后自动检查 `OTA_CHECK_URL` 指向的 `version.json`，版本号（日期）更晚则下载刷写并重启，无需用户操作。

### 手动

**方式 1：配网门户上传**

1. 长按触摸键 3s 进入配网门户
2. 手机连 `esp32-xxxx` → 浏览器自动弹出配置页
3. 底部"固件升级"区域选择 `.bin` 文件 → 上传

**方式 2：HTTP POST（正常运行时）**

```powershell
# 先查当前版本
curl.exe http://<设备IP>/version

# 推送固件（字段名固定为 update）
curl.exe -F "update=@.pio\build\esp32c3-supermini\firmware.bin" http://<设备IP>/update
```

成功返回 `OK - rebooting`，设备 1.5s 后自动重启。

> 手动 OTA 使用未知大小写入（`Update.begin(UPDATE_SIZE_UNKNOWN)`），适配 WebServer 上传阶段 `totalSize` 为 0 的特性；无进度查询接口。

### 发布新版本

**方式 A：本地 PowerShell 脚本**

```powershell
# 改 config.h 的 FIRMWARE_VERSION 为当天日期，然后：
.\scripts\release_ota.ps1 -AutoPush
```

脚本会自动：编译 → 生成 bin + version.json → push 到 `gh-pages` 分支（走临时 worktree，不污染主分支）。

**方式 B：GitHub Actions（打 tag）**

```powershell
git tag v20261204
git push origin v20261204
```

Actions 自动编译 → 部署到 GitHub Pages → 上传 bin 到 Releases。

### version.json 格式（部署在 GitHub Pages 的 firmware/ 目录）

```json
{
  "version": "2026.12.05",
  "url": "https://pm.covid.dynv6.net/firmware/pm2_fan_v2026.12.05.bin",
  "size": 1168688,
  "build_time": "2026-12-03 20:30:00"
}
```

⚠️ 发布顺序：先上传 `.bin` 文件 → 等 Pages 部署 → 再更新 `version.json`，否则设备会 404。

## 分区表

[partitions.csv](partitions.csv)：

| 分区 | 偏移 | 大小 | 说明 |
| --- | --- | --- | --- |
| nvs | 0x9000 | 20KB | Wi-Fi 凭据等 |
| otadata | 0xE000 | 8KB | OTA 启动选择（必需，缺失会导致 OTA 无法激活） |
| ota_0 | 0x10000 | 1.9MB | App slot A |
| ota_1 | 0x200000 | 1.9MB | App slot B |
| spiffs | 0x3F0000 | 64KB | 文件系统 |

Flash 4MB，双 OTA 分区为固件在线升级预留。OTA 失败自动回退旧分区，不会变砖。

## 项目结构

```
include/config.h      引脚、阈值、版本号、OTA URL
partitions.csv        双 OTA + otadata 分区表
src/main.cpp          主循环、模式状态机、触摸三档、WiFi/OTA 调度
src/WiFiManager.*     配网：多凭据、Captive Portal、DNS 劫持、断线重连、WebServer 重建钩子
src/OtaManager.*      OTA：自动升级(HTTP) + 手动升级(multipart 上传，UPDATE_SIZE_UNKNOWN)
src/sy210.*           SY210 粉尘传感器驱动
src/fan.*             PWM 调速与转速测量
src/ui.*              状态数据结构与界面刷新
src/Display.*         LovyanGFX 显示封装
scripts/release_ota.ps1  一键编译 + 生成 OTA 固件 + 推 gh-pages（CNAME 自动检测）
.github/workflows/ota_release.yml  GitHub Actions 自动发布（tag 触发）
```

> OTA 产物生成在 `.pio/ota/`（已忽略），发布时只推送到 `gh-pages` 分支的 `firmware/` 目录，主分支不跟踪固件二进制。
