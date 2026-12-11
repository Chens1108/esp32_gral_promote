# WebUI 与固件融合说明

`webui/index.html` 是写字机新版网页，计划替换 Grbl_ESP32 原
WebUI 页面（`Grbl_Esp32/data/index.html.gz`，ESP3D-WEBUI）。
服务端代码在 `Grbl_Esp32/src/WebUI/`，本页面按其现有
ESP3D 协议对接，融合时优先不改固件服务端。

## 页面使用的接口（与固件同源，相对路径）

| 功能 | 接口 | 说明 |
|---|---|---|
| 发送指令 | `POST /command`，字段 `commandText` | ESP3D 命令接口；回零 `$H`、点动 `$J=G91 X.. F..`、抬笔/落笔、暂停 `!`、继续 `~` 均走此接口 |
| 上传 G-code 到 SD 卡 | `POST /upload`，multipart，字段 `myfile`，参数 `path=/` | ESP3D 文件上传接口 |
| 启动 SD 卡任务 | 指令 `$SD/Run=/writing.gcode` | Grbl_ESP32 SD 运行命令 |
| 状态与坐标 | WebSocket `ws://<host>:81`，发 `?` 查询 | ESP3D 串口透传；解析 `<Idle\|MPos:x,y,z\|...>` 状态报告 |

## 部署方式（待定版）

- 当前页面约 3.2MB（内嵌完整笔画字体库 gzip+base64），
  超出默认 SPIFFS 分区容量，不能直接替换
  `Grbl_Esp32/data/index.html.gz` 烧入 Flash。
- 计划：页面与字体库都放 SD 卡，固件 WebServer 增加
  从 SD 卡提供静态文件的路由（或复用 ESP3D 的 SD 文件服务），
  页面改为从 SD 卡 `fontdata/medians/` 分片读取字体库后
  体积可降至几十 KB。字体库分片见 `fontdata/`。
- 抬笔/落笔目前用 Z 轴写法（`G0 Z5` / `G1 Z0`），
  硬件确认笔的抬落方式（舵机 / Z 轴电机）后统一替换
  页面与 G-code 生成中的指令。

## 融合步骤（后续）

1. 确认写字机硬件参数与抬笔方式，定版机器配置。
2. 固件 WebServer 支持从 SD 卡提供 `index.html` 与
   `fontdata/` 静态文件；页面字体库改为 SD 分片读取。
3. 实机验证 `/command`、`/upload`、WebSocket 状态三条链路，
   按固件实际响应修正页面 Backend 层。
4. 验证通过后移除原 ESP3D-WEBUI 页面与无用外设逻辑。
