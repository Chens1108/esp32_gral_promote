# WebUI 与固件融合说明（写字机）

`webui/index.html` 是写字机网页，由固件 WebServer 从 SD 卡提供，
与固件同源。服务端在 `Grbl_Esp32/src/WebUI/`，机器配置在
`Grbl_Esp32/src/Machines/writing_machine.h`（`Machine.h` 默认选中它）。

## SD 卡放什么（目录结构）

SD 卡格式化为 FAT32，根目录按下面放（电脑上直接拷）：

```
/webui/index.html          ← 本仓库 webui/index.html（约 3.4MB，内嵌字体）
/fontdata/latin.json       ← 仓库 fontdata/latin.json（备用，页面暂未用）
/fontdata/medians/2.json   ← 仓库 fontdata/medians/ 全部 8 个分片
...                        （备用，页面暂未用，见下）
/writing.gcode             ← 网页“开始书写”时自动上传，不用手动放
```

- 页面目前内嵌完整字体库，单文件就能跑；`/fontdata/*` 路由已
  备好，以后页面改分片加载时不用再动固件。
- 也可以把页面压缩成 `/webui/index.html.gz` 放卡上，固件优先
  发 .gz 版（带 gzip 头），加载更快；两个都在时用 .gz。
- SD 卡上没有网页时，`GET /` 回退到 SPIFFS 里的原 ESP3D 页面
  （需要另外烧 data 分区才有），再没有就显示固件内置提示页。
- 书写任务运行中（SD 忙）刷新页面会暂时拿不到 SD 上的网页，
  等任务结束或暂停后再刷新。状态查询走 WebSocket，不受影响。

## 最终协议（网页 ↔ 固件，已逐项核对代码）

| 功能 | 接口 | 说明 |
|---|---|---|
| 打开网页 | `GET /` | 固件优先流式发送 SD 卡 `/webui/index.html`（其次 `/index.html`，.gz 优先），没有再回退 SPIFFS 原页面 |
| 字体分片 | `GET /fontdata/*`、`/webui/*` | 直接映射 SD 卡同名路径，1KB 分块流式发送；旧 ESP3D 的 `GET /SD/*` 前缀保留兼容 |
| 发送指令 | `POST /command`，表单字段 `commandText` | 普通指令（`$H` 回零、`$J=...` 点动、`G0 Z5` 抬笔、`G1 Z0` 落笔、`$SD/Run=...`）进串口缓冲执行，响应 200 空体（缓冲满才回 `Error`）；`[ESPxxx]` 内部指令同步执行并回结果文本 |
| 实时指令 | 同上，`commandText` 为单字符 | `?` 状态、`!` 暂停、`~` 继续、`0x18` 软复位（急停）。固件在 trim 之前识别并直通——原代码 trim 会把 0x18 删掉导致急停失效，已修 |
| 上传 G-code | `POST /upload?path=/`，multipart 字段 `myfile` | 文件落到 SD 卡 `path` 目录下（原代码忽略 path、一律落根目录，已修；目录不存在自动建）。响应是 SD 文件列表 JSON，`status` 字段为 `Ok` 表示成功 |
| 启动书写 | 指令 `$SD/Run=/writing.gcode` | 上传成功后网页自动发；页间 `M0` 暂停换纸后，网页点“继续”发 `~` |
| 状态与坐标 | WebSocket `ws://<机器IP>:81` | 网页每 2 秒发 `?`，固件把收到的文本转发给 Grbl 内核（原代码 WebSocket 输入是空处理，已修），状态报告 `<Idle\|MPos:x,y,z\|...>` 以二进制帧广播回来，书写中带 `\|SD:百分比` 进度 |

注意：

- WebSocket 端口固定是 HTTP 端口 + 1（默认 80 → 81）。改了
  HTTP 端口设置，网页里的 81 也要跟着改。
- 认证（ENABLE_AUTHENTICATION）默认关闭。打开后网页没做登录，
  指令和上传会被拒，先别开。
- 抬笔/落笔默认 Z 轴写法（`G0 Z5` / `G1 Z0 F600`）。若最终
  用舵机抬笔：本固件没有现成舵机抬笔实现，需要另加代码，
  网页与 G-code 生成里的 Z 指令也要一起换。

## WiFi 怎么连

固件同一时间只跑一种模式（设置项 Radio/Mode），不是 STA+AP 双开：

1. 首次上电默认 AP 模式：手机/电脑连机器热点（默认名类似
   `GRBL_ESP`），浏览器打开 `192.168.0.1`
   （AP 默认网关，以串口日志打印的 IP 为准）。
2. 想让机器连家里路由器（STA）：用串口或网页指令设置
   SSID/密码并把 Radio/Mode 改成 STA，重启后从路由器或
   串口日志看机器 IP，浏览器打开该 IP。

## 烧录前清单

1. 打开 `Grbl_Esp32/src/Machines/writing_machine.h`，核对
   标了“待改”的：三轴 STEP/DIR 引脚、限位引脚、SD 卡 SPI
   引脚（默认 SCK18/MISO19/MOSI23/CS5）、每毫米步数、
   行程。引脚不对电机可能乱动，先不接电机空烧验证网页也行。
2. 没接限位开关时保持 `DEFAULT_HOMING_ENABLE 0`，不要点回零；
   手动把笔移到纸面左下角，`$X` 解锁后直接写。开关接好、
   方向确认后再开回零。
3. SD 卡按上面目录放好网页，插卡上电。
4. 编译烧录：`pio run -t upload`（默认已选 writing_machine）。
   SPIFFS 的 data 分区不用烧（网页在 SD 卡上）。
5. 连热点打开网页，日志应显示机器状态从“未连接”变为
   Idle/坐标更新；先点动 X/Y 各走 10mm 核对方向和步数，
   再抬笔/落笔看 Z 方向，最后写一页小字验证。

## 还没验证的（需实机）

- 以上协议按代码核对，未在真 ESP32 上跑过：SD 流式发
  3.4MB 页面的速度与稳定性、WebSocket 状态回传、
  上传后 `$SD/Run` 启动、M0 页间暂停后 `~` 继续。
- 电机方向、步数、限位极性、Z 抬笔高度都需实机标定
  （可用 `$100`~`$122` 等设置在线改，改完 `$` 查看）。
