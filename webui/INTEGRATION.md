# WebUI 与固件融合说明（写字机）

`webui/index.html` 是写字机网页。页面瘦身后本体约 288KB，
放在 ESP32 Flash 的 SPIFFS 分区里（烧录时 `uploadfs` 写入，
源文件在 `Grbl_Esp32/data/index.html`，与 `webui/index.html`
是同一份，改网页时两处都要同步）；汉字/英文字体库不内嵌，
运行时从 SD 卡 `/fontdata/` 按需加载。服务端在
`Grbl_Esp32/src/WebUI/`，机器配置在
`Grbl_Esp32/src/Machines/writing_machine.h`（`Machine.h` 默认选中它）。

## SD 卡放什么（目录结构）

SD 卡格式化为 FAT32，根目录按下面放（电脑上直接拷）：

```
/fontdata/latin.json       ← 必需，仓库 fontdata/latin.json
/fontdata/medians/2.json   ← 必需，仓库 fontdata/medians/ 全部 8 个分片
...                        （2.json ~ 9.json，一个都不能少）
/writing.gcode             ← 网页“开始书写”时自动上传，不用手动放
```

- 网页本体不再放 SD 卡（在 Flash 里）。SD 上旧的
  `/webui/index.html` 可以删掉；留着也行，固件优先用
  SPIFFS 里的页面，SD 网页只作回退。
- 字体分片按需串行加载：用到哪个码点区间的字才下载哪个
  分片（最大约 1.4MB），加载后浏览器缓存。分片也可以压缩成
  `2.json.gz` 等放卡上，固件优先发 .gz 版，加载更快。
- 网页启动先请求 `GET /fontdata/status` 检测字体库：缺哪个
  文件，日志和纸面红字会明确报缺哪个，并提示把仓库
  `fontdata` 文件夹整体拷到 SD 卡根目录。SD 没插/字体不全时
  汉字无法预览与生成 G-code，英文同样依赖 latin.json
  （内置中文标点/数学符号不依赖 SD 卡）。
- 书写任务运行中（SD 忙）字体分片和文件列表暂时拿不到，
  等任务结束或暂停后再刷新。状态查询走 WebSocket，不受影响。

## 烧录（两步：固件 + 网页）

ESP32-WROOM-32 是 4MB Flash。默认 `min_spiffs.csv` 的
SPIFFS 只有 192KB，放不下 288KB 的页面，所以改用仓库根目录
`partitions_writing.csv`：app0 1.94MB + SPIFFS 1MB。
代价是取消 OTA 双 app 分区，网页 `/updatefw` 在线升级固件
不可用，以后升级固件走 USB 烧录。分区表变了，第一次必须
完整烧录（下面两步都做），不能只更新其中一步。

VSCode + PlatformIO 插件，或命令行：

```bash
pio run -t upload      # 1. 烧固件（含新分区表）
pio run -t uploadfs    # 2. 把 Grbl_Esp32/data/（网页）烧进 SPIFFS
```

VSCode 里对应底部状态栏的 Upload 按钮，和 PlatformIO 面板
Project Tasks → release → Platform → Upload Filesystem Image。
只改网页时只需重跑第 2 步（uploadfs）；只改固件时跑第 1 步。

## 最终协议（网页 ↔ 固件，已逐项核对代码）

| 功能 | 接口 | 说明 |
|---|---|---|
| 打开网页 | `GET /` | 固件优先发 SPIFFS `/index.html`（原始文件优先于 .gz），没有再回退 SD 卡 `/webui/index.html`、`/index.html`，再没有显示内置提示页 |
| 字体库检测 | `GET /fontdata/status` | 返回 JSON：`mounted` 是否挂载、`busy` 是否忙、`latin` 与 `medians.2`~`medians.9` 各自 `exists`/`size`。SD 忙时只回 mounted/busy，不逐个查文件 |
| 字体分片 | `GET /fontdata/*`、`/webui/*` | 直接映射 SD 卡同名路径，1KB 分块流式发送，同名 .gz 优先；旧 ESP3D 的 `GET /SD/*` 前缀保留兼容 |
| SD 文件列表 | `GET /sd/gcode/list` | 列 SD 根目录 `.gcode`/`.nc` 文件，JSON：`mounted`、`busy`、`files:[{name,size}]`（size 为原始字节数） |
| 查看 SD 文件 | `GET /sd/gcode/view?file=名&max=65536` | 流式回前 max 字节文本（默认 64KB、上限 256KB，不全载入内存）；响应头 `X-File-Size` 总大小、`X-Truncated` 是否截断 |
| 删除 SD 文件 | `POST /sd/gcode/delete?file=名` | 返回 `{"status":"Ok"}`；书写中 SD 忙拒绝删除 |
| 下载 SD 文件 | `GET /SD/名` | 静态流式发送整文件，网页下载按钮走这个 |
| 运行 SD 文件 | 指令 `$SD/Run=/名` | 网页文件列表“运行”按钮走指令通道下发 |
| 发送指令 | `POST /command`，表单字段 `commandText` | 普通指令（`$H` 回零、`$J=...` 点动、`G0 Z5` 抬笔、`G1 Z0` 落笔、`$SD/Run=...`）进串口缓冲执行，响应 200 空体（缓冲满才回 `Error`）；`[ESPxxx]` 内部指令同步执行并回结果文本 |
| 实时指令 | 同上，`commandText` 为单字符 | `?` 状态、`!` 暂停、`~` 继续、`0x18` 软复位（急停）。固件在 trim 之前识别并直通——原代码 trim 会把 0x18 删掉导致急停失效，已修 |
| 上传 G-code | `POST /upload?path=/`，multipart 字段 `myfile` | 文件落到 SD 卡 `path` 目录下（原代码忽略 path、一律落根目录，已修；目录不存在自动建）。响应是 SD 文件列表 JSON，`status` 字段为 `Ok` 表示成功 |
| 启动书写 | 指令 `$SD/Run=/writing.gcode` | 上传成功后网页自动发；页间 `M0` 暂停换纸后，网页点“继续”发 `~` |
| 状态与坐标 | WebSocket `ws://<机器IP>:81` | 网页每 2 秒发 `?`，固件把收到的文本转发给 Grbl 内核（原代码 WebSocket 输入是空处理，已修），状态报告 `<Idle\|MPos:x,y,z\|...>` 以二进制帧广播回来，书写中带 `\|SD:百分比` 进度 |

SD 文件接口的安全边界：文件名只允许根目录基名（无 `/`、
无 `..`），扩展名只认 `.gcode`/`.nc`；查看/删除/列表在
SD 忙（书写中）时直接拒绝或回 busy，不抢 SD。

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

1. 硬件参数已按 FluidNC 配置 config-fixed.yaml 写死在
   `Grbl_Esp32/src/Machines/writing_machine.h`：CoreXY 运动学；
   X 电机 STEP25/DIR26（取反）/DIS27，Y 电机 STEP33/DIR32/DIS23；
   Z 舵机 GPIO17（Z8=抬笔 500us，Z0=落笔 1000us，假设待实测）；
   SD SPI SCK16/MISO15/MOSI21/CS22、1MHz；80 步/mm，
   行程 X300/Y200/Z8。FluidNC 的 user_outputs
   （GPIO14/13/4/19/18/5 启动置高）用途不明，未实现。
2. 无限位开关，回零/硬限位/软限位全关，不要点回零；
   手动把笔移到纸面左下角，`$X` 解锁后直接写。
   首次烧录后先发 `$RST=*` 清旧 NVS 设置，否则旧参数
   会覆盖新默认值（方向掩码、步数等）。
3. SD 卡按上面目录放好 `fontdata`（latin.json + medians 8 片），
   插卡上电。
4. 编译烧录两步：`pio run -t upload` 再 `pio run -t uploadfs`
   （默认已选 writing_machine，新分区表见上）。
5. 连热点打开网页：日志应先报“SD 卡字体库齐全”，示例文字
   笔画加载出来，机器状态从“未连接”变为 Idle/坐标更新；
   左侧“SD 卡文件”区点刷新能列出卡里的 .gcode 文件；
   先点动 X/Y 各走 10mm 核对方向（CoreXY 单轴动时两电机
   同转，对角方向才单电机转），再抬笔/落笔看舵机角度
   是否 Z8 抬起、Z0 落下，最后写一页小字验证。

## 还没验证的（需实机）

- 以上协议按代码核对，未在真 ESP32 上跑过：SPIFFS 发页面、
  SD 流式发 1.4MB 字体分片的速度与稳定性、`/fontdata/status`
  与 `/sd/gcode/*` 新接口、WebSocket 状态回传、上传后
  `$SD/Run` 启动、M0 页间暂停后 `~` 继续。
- 新分区表第一次烧录后，旧 OTA 分区里的固件不再可用，
  确认 USB 烧录通道正常再刷。
- CoreXY 方向、舵机抬/落笔映射（Z8/Z0 与 500/1000us
  对应关系为假设）、使能极性都需实机标定
  （可用 `$100`~`$122` 等设置在线改，改完 `$` 查看）。
