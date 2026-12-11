# 字体库（笔画中线数据）

`medians.json`：9574 个汉字的笔画中线点列，格式为
`{"字": [[[x, y], ...], ...], ...}`，外层数组为笔画（按笔顺），
内层为该笔中线轨迹点。坐标为 1024×1024 网格、y 轴向上，
基线偏移约 124（y 范围约 -124 ~ 900）。

用途：写字机书写轨迹生成。按字号缩放、按排版位置平移后，
逐笔生成 G-code（抬笔移动 → 落笔 → 沿中线书写 → 抬笔）。
参考实现见 `tools/median_to_gcode.py`，网页端实现见 `webui/`。

部署计划：本文件后续放入写字机 SD 卡，由 ESP32 固件提供给
嵌入网页按需读取，避免占用固件 Flash。

## 数据来源与许可

数据来自 [Make Me a Hanzi](https://github.com/skishore/makemeahanzi)
项目（graphics.txt，仅提取 medians 字段并转存为 JSON，未修改
笔画数据本身）。原始字形源自 Arphic Technology 的
Arphic PL KaitiM GB / Arphic PL UKai 字体，
Copyright (C) 1999 Arphic Technology Co., Ltd.，
按 Arphic Public License 使用与再分发。
