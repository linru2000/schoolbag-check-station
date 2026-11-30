# rf_probe.py —— CPH-305F 串口联调工具

Mac 上验证超频汇 UHF 读写器协议、看标签、调功率用。只依赖标准库 + pyserial。

## 怎么跑

本机 pyserial 3.5 装在系统 Python 3.9 的用户目录（`~/Library/Python/3.9/...`），
所以**真机联调要用 `/usr/bin/python3`，不要加 `-I`**（`-I` 会屏蔽用户目录，Homebrew 的 python3 也没装 pyserial）。
离线自检 `selftest` 不需要 pyserial，任何 python3 都行。

```bash
/usr/bin/python3 tools/rf_probe.py selftest     # 离线自检，不需要串口
/usr/bin/python3 tools/rf_probe.py ports        # 列出 /dev/cu.*
/usr/bin/python3 tools/rf_probe.py version      # 0x40 固件版本（真机应为 5.3.7 / 类型 7）
/usr/bin/python3 tools/rf_probe.py params       # 0x42 读 15 个工作参数
/usr/bin/python3 tools/rf_probe.py set-power 20 # 读回->改->写回->再读核对
/usr/bin/python3 tools/rf_probe.py set-mode passive   # passive / active / trigger
/usr/bin/python3 tools/rf_probe.py set-filter 0       # 过滤时间 秒，0=每次都上报
/usr/bin/python3 tools/rf_probe.py set-beep off
/usr/bin/python3 tools/rf_probe.py once         # 0x22 盘存一次，收 1 秒内所有标签
/usr/bin/python3 tools/rf_probe.py watch        # 循环盘存，打印 +新增 -消失，Ctrl-C 退出
/usr/bin/python3 tools/rf_probe.py raw 40       # 任意帧码 [参数...]，自动补头和校验
/usr/bin/python3 tools/rf_probe.py -v once      # -v 打印收发原始十六进制
```

全局参数：`-p` 串口（默认自动选唯一的 `/dev/cu.usbserial*` / `/dev/cu.wchusbserial*`），`-b` 波特率（默认 115200），`-v` 原始字节。

## 到货当天建议顺序

1. `ports` 确认 CH340 出现（没有就装 CH340 驱动，厂家资料包里有）。
2. `-v version`，看到 `52 46 01 00 00 40 ...` 说明线、波特率、校验都对。
3. `params` 记下出厂值（真机日志：功率 30、间隔 30ms、被动模式、蜂鸣开、天线 1、过滤 0）。
4. `set-mode passive` 保证上电不自动盘存，`set-filter 0` 让每次 `once` 都能看到全部标签。
5. 放几张课本标签，`once` / `watch` 看 EPC 和 RSSI；`set-power` 从 10 往上调，找书包里能稳定读全、又不会读到隔壁书包的功率。
6. `watch` 时拿走 / 放回一本，看 `-EPC` / `+EPC` 的反应时间。

## 代码结构（ESP32 固件对照用）

| 函数 / 类 | 作用 |
|---|---|
| `checksum(data)` | `(-sum(data)) & 0xFF`，从 `R` 算到校验前一字节 |
| `build_frame(code, params, frame_type, addr)` | 拼帧：`RF` + 类型 + 地址 + 帧码 + 长度(大端) + 参数 + 校验 |
| `tlv(t, value)` | 拼一个 TLV |
| `FrameParser.feed(bytes)` | 流式解析，返回完整帧列表；假帧头/坏校验前移一字节，半帧留缓冲 |
| `parse_tlvs(bytes)` | 参数区 -> `[(type, value)]` |
| `parse_tag(value)` | 0x50 的值 -> `Tag(epc, rssi, tid, user, time)` |
| `tags_in_frame(frame)` | 从 0x22 响应或 0x80/0x81 通知里取所有标签 |
| `parse_version(frame)` | 0x40 响应 -> `("5.3.7", 7)` |
| `decode_work_params / encode_work_params` | 0x23 的 15 字节 <-> 有序字典，字段顺序见 `WORK_PARAM_FIELDS` |
| `Reader` | pyserial 封装：`command()` 等指定帧码的响应，`inventory_once()` 收窗口内全部标签 |
| `merge_tags(frames)` | 多帧标签按 EPC 合并：次数、最强 RSSI |

RSSI 按原始 1 字节无符号打印（文档示例 0xC3 = 195），真机数值含义待到货对照。
