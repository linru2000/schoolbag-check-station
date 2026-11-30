# 书包检查站

孩子把书包往垫子上一放，ESP32 通过垫子下面的 UHF RFID 模块读出包里所有贴了标签的课本，按课表比对，板载状态灯、圆屏和手机网页提示"装齐了"还是"缺哪本"。

```
书包 ─放在─▶ 放包垫（底下是 CPH-305F 模块，天线朝上）
                     │ UART 115200
                     ▼
                   ESP32 ──Wi-Fi──▶ 手机浏览器 http://shubao.local
                     │
            板载 RGB 状态灯 + 1.28 寸圆屏
```

## 目录

| 路径 | 内容 |
|---|---|
| `firmware/` | ESP32 固件（PlatformIO + Arduino） |
| `firmware/lib/RfProtocol/` | 读写器串口协议（纯 C++，有单元测试） |
| `firmware/lib/BagCheck/` | 课表 → 需要的书 → 比对（纯 C++，有单元测试） |
| `firmware/src/` | `Reader` 驱动模块、`Store` 存储、`WebApp` 网页接口、`Indicator` 灯条、`main.cpp` 状态机 |
| `firmware/data/` | 烧进 LittleFS 的文件：`index.html` 手机页面、默认 `timetable.json`、`config.example.json` |
| `firmware/tools/ota.py` | 网页 OTA 升级脚本：编译后把固件通过 Wi-Fi 传给板子，不用拆下来接 USB |
| `firmware/partitions_ota.csv` | ESP32-S3 分区表（两个 app 分区，OTA 用）；`tools/build_stamp.py` 编译时生成 `include/BuildStamp.h` 的编译时间 |
| `tools/rf_probe.py` | Mac 上的串口联调脚本（USB-TTL 直连模块用） |
| `tools/mock_server.py` | 假后端，没硬件时在电脑上调网页 |
| `开发资料/`（不在仓库里） | 模块规格书、厂家协议文档与 SDK 是厂家资料，没有随仓库提供，需要的话向模块厂家索取 |

## 硬件

| 物品 | 说明 |
|---|---|
| ESP32 开发板 | 经典 ESP32（WROOM）。**WROVER 带 PSRAM 的板子 GPIO16/17 被占用**，要在 `platformio.ini` 里把 `RF_UART_RX/TX` 改成 25/26 |
| CPH-305F 款式一（TTL） | 3.3V TTL，自带陶瓷天线，5V 供电峰值 2A |
| UHF 不干胶标签 | EPC Gen2，Impinj M730/M750 或 NXP UCODE 9 芯片，纸质款，100 张 |
| 5V ≥2A 电源 | 模块与 ESP32 共地，模块 5V 直接从电源取 |
| 状态灯 | 用开发板板载的那颗 RGB 灯（WS2812，GPIO48 或 GPIO38，固件两个脚都发），不用外接。早期外接的 9 颗 WS2812 灯条已拆除 |
| 1.28 寸圆屏 GC9A01（8 针方板） | 240×240 IPS，4 线 SPI，3.3~5V 供电（接 5V），带 BLK 背光脚；选 8 针方板而不是 7 针圆板，因为能调背光、四角有安装孔 |
| USB-TTL（CP2102） | 电脑直连模块调试用 |

### 接线

完整接线图见 [docs/接线图.png](docs/接线图.png)（矢量版 `docs/接线图.svg`）。

| CPH-305F 6Pin | 接到 |
|---|---|
| +5V、+5V | 5V 电源正极（与 ESP32 VIN 同一路） |
| GND、GND | 电源负极 + ESP32 GND（必须共地） |
| TXD | ESP32 GPIO16（RX2） |
| RXD | ESP32 GPIO17（TX2） |

| 其他 | ESP32 |
|---|---|
| 状态灯 | 板载 RGB 灯，不用接线（GPIO4 现在空闲，可接蜂鸣器等） |

| 圆屏 8 针（按板上丝印顺序） | ESP32-S3 |
|---|---|
| GND | GND |
| VCC | 5V（模块自带稳压，3.3~5V 都行；实测接板子的 3V3 排针背光不亮，接 5V 正常） |
| SCL | GPIO12 |
| SDA | GPIO11 |
| RES | GPIO14 |
| DC | GPIO9 |
| CS | GPIO10 |
| BLK | GPIO13（背光调光，不接也能亮） |

SPI 时钟 20MHz（杜邦线飞线下 40MHz 初始化可能失败，表现为背光亮、全黑）。不接屏幕固件照常工作；`/api/state` 的 `screen.ok` 只说明驱动初始化了，屏幕没接也会是 true（SPI 写出去没有回读）。

引脚和灯珠数都在 `firmware/platformio.ini` 的 `build_flags` 里改。要换回外接灯条：`LED_PIN=4`、`LED_COUNT=9`，去掉 `LED_PIN2`，加回 `ONBOARD_RGB_PINS=48,38`，固件会自动用回三组灯的显示方式。

### 贴标签

封底内侧靠书脊贴。**同一摞书的标签不要贴在同一位置**，按书轮换左上/右上/左下/右下四个位置，否则相邻标签互相失谐会漏读。先贴 5 本测试。

## 第一次烧录

```bash
brew install platformio
cd firmware
cp data/config.example.json data/config.json   # 填 Wi-Fi 名和密码
pio run -e esp32s3 -t upload                    # 烧固件（经典 ESP32 用 -e esp32dev）
pio run -e esp32s3 -t uploadfs                  # 烧 data/ 里的网页和配置
pio device monitor                              # 看串口日志
```

Python 脚本要用系统自带的 `/usr/bin/python3`（pyserial 装在它的用户目录里；Homebrew 装 PlatformIO 时带进来的 python3 排在 PATH 前面但没有 pyserial）。
`uploadfs` 会把 `data/` 整个覆盖到板子上，**登记过的书和课表会被清掉**，正式使用后不要再执行：改固件用 OTA（见下文"固件升级"），改网页用 `tools/ota.py --only-page`。

ESP32-S3 板子第一次烧录若报"Device not configured"，拔线、按住 BOOT 再插上，烧完按一下 RST。

启动后串口会打印模块固件版本、Wi-Fi IP。手机连同一 Wi-Fi，打开 `http://shubao.local`（或 IP）。串口日志走 UART0，也就是板子上标 "UART"/"COM" 的那个 USB 口（不是芯片原生 USB 口）。

### 换 Wi-Fi（不用接电脑）

- **还连得上原来的网络**：网页"设置"页的"Wi-Fi"卡片，点"扫描附近的 Wi-Fi"，选一个，输入密码，连接。
- **连不上任何记住的网络**（换了地方、路由器改了密码）：装置自己开热点 `shubao-setup`（密码 `shubao123`），屏幕上显示热点名、密码和地址 `192.168.4.1`。手机连上热点后会自动弹出设置页（没弹就手动打开 `192.168.4.1`），同样在"Wi-Fi"卡片里选网络。
- **先试后存**：保存时先用新密码试连 15 秒，连上才写进配置；连不上自动回到原来的网络并在页面上提示原因，不会因为输错密码把装置弄丢。实测输错后 8 秒回到原网络。
- **最多记住 3 个网络**（比如家里 Wi-Fi 和手机热点），开机时连信号最好的那个，可在卡片里"忘记"。
- 换网络后 IP 会变，连上后屏幕底部显示新 IP 30 秒，`shubao.local` 一直可用。只支持 2.4GHz。
- **同名热点有多个时连信号最强的那个**（Mesh、几个路由器用同一个名字）。ESP32 默认扫到第一个就连，重启后连到近的还是远的全凭运气；固件改成扫完所有信道再按信号排序。`GET /api/wifi` 和 `/api/state` 的 `net` 里有 `bssid`、`channel`、`rssi`，能看到连的是哪一个。信号低于 -70dBm 时上传固件会经常中断。
- 热点模式下没有外网、对不了时：网页打开时会把手机的时间发给装置，所以没有路由器也能按正确的日期检查（此时没有天气预报，不检查雨具）。

### 串口调试命令

在 `pio device monitor` 里按键：`c` 立即检查，`e` 开始登记，`i` 回待机，`p` 打印最近 5 秒读到的标签，`s` 打印完整状态 JSON，`w` 扫描 Wi-Fi，`l` 灯环自检（红绿蓝白各 1 秒再逐颗点亮），`x` 停止自检，`o` 灯环全灭保持，`W` 关 Wi-Fi 20 秒（排查灯环闪烁用），`h` 帮助。

状态灯驱动只在画面变化时才发送数据，待机时完全不刷新。

## 使用流程

网页"物品"页点"开始登记"，读到标签后在那张标签的卡片上选类型（每个标签各选各的），再起名字保存。类型有四种：
- **课本**：选科目，按课表决定那天要不要带。
- **每天都带**（水杯、餐具、文具袋）：每个上学日都检查，缺了同样提醒。
- **雨具**（雨伞、雨衣）：预报有雨时至少要带一件，不下雨不提醒。
- **书包**：给书包本身贴一张标签。登记后待机时每秒轮询一次，**只有读到书包标签才开始检书**，桌上随手放一本书不会误触发；没登记书包标签时任何标签都会触发。只需登记 1 个。

已登记的东西按这四类分组显示。没有读写模块时可以展开"手动添加"，选类型后直接输入标签 EPC 录入。

1. **登记**：网页"物品"页 → 把一本书（或水杯、雨伞、书包）单独放垫子上 → 开始登记 → 候选 EPC 出现，卡片上问"这是什么？"→ 选类型（扫到了不对的标签就把不相关的东西拿远，点"重新扫描"：清空候选重读一遍；登记只认点了开始/重新扫描之后读到的标签；类型选错了直接点另一个）→ 填名称（课本还要选科目）、保存。每件做一次。
2. **填课表**：网页"课表"页，周一到周五各勾科目。临时调整（某天多带美术用品、某天不上体育）在同一页按日期加。周末补课就给那天"多带"要上的课本：课表里没课的日子一旦加了书，就按上学日检查，周五晚上也会指向周六而不是周一。
3. **设置**：网页"设置"页可以拖动读写器信号强度（0~30 dBm，立即生效）和"几点以后按明天课表"。
4. **每天用**：晚上收拾书包后往垫子上一放，找齐了立刻出结果（最快约 1 秒），没找齐到 3 秒（`checkMaxMs`）就转到结果界面显示还缺什么，之后继续找，晚读到的会自动补上（18 点以后自动按明天的课表）。检查期间模块跑连续盘存（每秒约 12 轮），配置 `continuousCheck: false` 可退回每 300ms 盘存一次。
   - 状态灯是板载的一颗 RGB 灯，用颜色和闪法区分：待机不亮，检查中黄闪，登记中紫色呼吸。结果态：

     | 结果 | 板载灯 |
     |---|---|
     | 都齐了（多带也算） | 绿色常亮 |
     | 只缺课本 | 红色闪 |
     | 只缺日常物品（水杯等） | 红绿交替 |
     | 课本和日常物品都缺 | 红色常亮 |
     | 缺雨具 | 在上面的基础上每轮插入一下蓝色（只缺雨具 = 绿蓝交替） |

     网页红色大字列出具体缺哪件；多带只在网页提示。
   - **雨具（状态灯插入蓝色）**：在"物品"页选"☔ 雨具"登记雨伞、雨衣。目标日（今天或下个上学日）白天 6~18 点的最大降水概率达到阈值（默认 50%）就算下雨天，书包里至少要有一件雨具；一件都没有时，状态灯在上表的基础上插入蓝色闪烁，网页列出"雨具"。带了任意一件蓝灯就灭。不下雨时带不带都不提示，也不算多带。没登记雨具时不检查。
     预报来自 Open-Meteo（免费、不要密钥），联网后立刻取一次，之后每小时刷新；取不到预报时这次不检查雨具，预报晚到或变了会自动重算。设置页"雨具检查"可选"按天气预报 / 一律当下雨 / 不检查"，"一律当下雨"用来演示蓝灯；位置默认上海静安，可改经纬度。
   - **圆屏**：最外圈色环表示状态，中间是文字。
     - 待机：大号时间、目标日、天气一行（"有雨 92% · 带雨具" 蓝 / "不下雨 5%" 黄）。圆环是**目标日温度环**：顶部一段点亮，长度按温差定（温差 0℃ 占 1/3 圆周，≥15℃ 占 1/2），颜色 0℃ 蓝 → 20℃ 绿 → 27℃ 黄 → 40℃ 红，亮段两端在内圈标最低/最高温并用小三角指向环；暗灰段沿同一比例外推渐变。没有预报时整圈暗灰。
     - 检查中：黄色弧线转圈。装齐了：绿环、对勾、"N 件都在包里"。缺东西：红环，"还缺 N 项"，逐行列出缺的物品名，缺雨具那行蓝色，超过 5 行每 3 秒翻页。只缺雨具：蓝环。登记中：紫环。
     - 背光：按设置页"屏幕"卡片的亮度常亮；夜间时段（默认 22:00~06:00）待机时熄屏，书包一放上来立刻点亮；起止相同表示不熄屏。时钟没对好时不熄屏。
     - 看不到实物屏时，打开 `http://192.168.110.78/api/screen.bmp` 能看到和屏上一模一样的画面（固件把当前画面渲染成 BMP）。
   - **结果只升不降**：判缺以后书包不拿走，固件继续找缺的那件，后来读到了就转绿；绿灯不会因为某轮没读到又变红。
   - **书包不拿走，结果一直显示**：结果态没有超时，只要书包、课本、日常物品里任何一个登记过的标签还读得到，就算书包还在。全部标签连续 5 秒都读不到才算拿走，回到待机；之后再读到书包标签才开始下一次检查。补了东西要把包拿开再放回来，才会重新检查。
   - **目标日**：`cutoffHour`（默认 18 点）之前检查今天的课，之后检查下一个上学日。周五晚上和整个周末都按周一的课表检查，课表里留空的日子（周六、周日）会被跳过。刚通电时钟还没对好，固件会先等 NTP 最多 20 秒再检查；要是检查时时钟还没对好，对好之后会自动按正确的日期重算一次。

## 网页接口

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/state` | 当前状态（模式、目标日、需要/缺少/多带/未知、模块信息、`bag.registered/present`、`rain` 雨具要求与是否带了、`weather` 目标日预报含 `tmin/tmax`、`screen.ok/backlight`） |
| WS | `/ws` | 连接即推一次 state，之后状态变化和每 5 秒心跳推送 `{"type":"state",...}` |
| GET/PUT | `/api/books` | `[{"epc","name","subject","kind"}]`，kind 为 book / daily / rain / bag，缺省 book |
| GET/PUT | `/api/timetable` | `{"subjects":[...],"days":{"mon":[...],...}}` |
| GET/PUT | `/api/overrides` | `{"YYYY-MM-DD":{"addBooks":[epc],"removeSubjects":[科目]}}` |
| GET/PUT | `/api/config` | 运行参数（GET 不返回 Wi-Fi 密码）；PUT `{"power":15}` 即时改功率；雨具相关：`readerBeep`（读写模块自带蜂鸣器，试验）；`rainMode`（auto / on / off）、`rainProb`（降水概率阈值 %）、`lat`、`lon`；屏幕：`screenRotation`（0~3）、`screenBrightness`（1~100）、`screenNightFrom` / `screenNightTo`（小时） |
| GET | `/api/screen.bmp` | 圆屏当前画面（24 位 BMP，240×240），排查排版用 |
| GET | `/api/wifi` | 当前网络（mode: sta / ap、ssid、ip、rssi）、记住的网络名 `saved`、试连状态 `state`（idle / connecting / ok / failed）和 `error`。不返回密码 |
| GET | `/api/wifi/scan` | 带 `?start=1` 开始扫描；不带参数取结果 `{"scanning":bool,"networks":[{"ssid","rssi","open"}]}` |
| POST | `/api/wifi` | 表单 `ssid`、`pass`（放请求体里）。先试连，连上才保存；结果用 `GET /api/wifi` 轮询 |
| DELETE | `/api/wifi?ssid=` | 忘记一个记住的网络 |
| POST | `/api/time?epoch=` | 时钟没对好时用手机时间对时（能联网对时的时候忽略） |
| POST | `/api/restart?flags=N` | 重启。`flags` 是排查用的诊断开关（见"排查备注"），不带就是普通重启 |
| POST | `/api/check` | 立即检查 |
| POST | `/api/enroll/start` `/api/enroll/stop` | 登记模式。登记中再发一次 `start` 就是"重新扫描"：清空候选、重新计时 |
| POST | `/api/update` | OTA 升级：multipart 上传 `firmware.bin`（字段名任意）。写入成功回 `{"ok":true,"bytes":N,"restart":true}` 并在 0.8 秒后重启；失败 HTTP 400 `{"ok":false,"error":"..."}`，板子继续跑旧固件。上传期间读写器不轮询（`fw.updating` 为 true）；连接中途断开或 15 秒没数据会自动放弃这次升级并恢复轮询 |
| POST | `/api/page` | 更新网页：multipart 上传 `index.html`，写进 LittleFS（先写临时文件再改名，JSON 数据不动）。成功 `{"ok":true,"bytes":N}`；失败 HTTP 400 `{"ok":false,"error":"..."}` |

PUT 成功返回保存后的对象；失败 HTTP 400 `{"error":"..."}`。

`/api/state` 里的 `fw` 对象是固件信息：`version`（`firmware/src/Version.h` 里手改）、`built`（编译时间，每次编译自动更新）、`chip`、`flashSize`、`sketchSize`、`partition`（当前跑在 app0 还是 app1）、`ota`（分区表是否有第二个 app 分区，false 就不能 OTA），以及排查用的 `reset`（上次重启原因）、`heap` / `heapMin`（空闲内存）、`stackFree`（主循环栈最小剩余）。`netLog` 是保存在 RTC 内存里的事件日志（开机原因、Wi-Fi 连接、上次崩溃的摘要），重启和崩溃后都还在，断电才清。

### 固件升级（OTA）

板子装好以后不用再拆回来接 USB，改完固件通过 Wi-Fi 升级：

```bash
cd firmware
pio run -e esp32s3                                   # 编译，产物 .pio/build/esp32s3/firmware.bin
/usr/bin/python3 tools/ota.py 192.168.110.78         # 或 shubao.local；上传 → 等重启 → 用 /api/state 确认新的编译时间
```

也可以在手机网页"设置"页底部的"固件升级"里选 `firmware.bin` 上传，页面显示上传进度，板子重启后自动显示新版本。
改了 `firmware/data/index.html` 也不用 `uploadfs`：`/usr/bin/python3 tools/ota.py 192.168.110.78 --only-page` 把网页传上去（固件和网页一起改就用 `--page`，先升固件再传网页）。
升级前改一下 `firmware/src/Version.h` 的 `FW_VERSION` 更好认；不改也能靠 `built` 编译时间区分新旧。
升级只写固件分区，LittleFS 上的书、课表、配置都不动。写入过程约 10~30 秒，期间不要断电；上传的文件校验不过（不是 ESP32 镜像、芯片型号不符、写入出错）板子会回错误并继续跑旧固件。

**第一次要接 USB 烧一次**：现在板子上的固件没有 `/api/update`，而且用的 `huge_app.csv` 分区表只有一个 app 分区。`platformio.ini` 的 esp32s3 已改用 `partitions_ota.csv`（两个 3MB app 分区，需要 8MB flash 的板子，DevKitC-1 N8 就是），它把 LittleFS 放在和 `huge_app.csv` 完全一样的位置，所以只需 `pio run -e esp32s3 -t upload` 烧固件，**不用也不要 `uploadfs`**，登记过的书和课表都还在。烧完串口会打印 `[boot] 固件 1.1.0，编译于 ...`，`GET /api/state` 里 `fw.ota` 应为 true。然后 `/usr/bin/python3 tools/ota.py 192.168.110.78 --only-page` 把带"固件升级"入口的新网页传上去，之后固件和网页就都走 Wi-Fi 了。烧录时 esptool 会打印 `Detected flash size`，必须是 8MB；`fw.flashSize` 也能看到。

经典 ESP32（`esp32dev`，4MB flash）仍用 `huge_app.csv`，没有第二个 app 分区，`/api/update` 会回"无法开始升级"，只能 USB 烧。

## 开发

```bash
cd firmware
pio test -e native          # 协议库 + 比对逻辑单元测试（不需要硬件）
pio run -e esp32s3          # 编译固件（经典 ESP32 用 -e esp32dev）
/usr/bin/python3 tools/ota.py 192.168.110.78     # 通过 Wi-Fi 把编译好的固件升级到板子
/usr/bin/python3 ../tools/mock_server.py   # http://localhost:8080 用假数据调网页（含假的 /api/update，可以试升级界面）
```

## 模块到货后的验收清单

1. `/usr/bin/python3 tools/rf_probe.py version`：能读到固件版本，说明串口、电平、波特率都对。
2. `rf_probe.py params` 查看出厂参数；`once` 放一张标签能读到 EPC。
3. 烧固件，串口看到 `[reader] firmware x.y.z`。
4. 贴标 5 本书摞起来装进书包放垫子上，按 `c` 检查 20 次，每次都读全；漏读就调标签位置或 `power`。
5. 按真实课表装包：装齐 → 绿；少一本 → 红且网页指出是哪本；多一本 → 绿加"多带"提示。
6. 一本书放在垫子外 50cm，不应被计入；被计入就把 `power` 调低。
7. 改课表、加临时调整后结果随之变化；断电重启后数据仍在。

## 排查备注

- **只用 5V 适配器供电，不做电池/充电宝供电（1.6.0 起去掉了省电休眠功能）。** 2026-11 试过几种充电宝和从 USB 口取电的方案，结论是都不行：读写器发射瞬间要 1~2A，USB 取电供不上这个峰值，实际发射功率跟着掉。表现是 30dBm 时一阵阵崩溃重启，把功率降到 20dBm 不崩了，但书包里的标签基本读不到（20~30dBm 每一档都读不全）。另外多数充电宝在小电流时会自动关输出（实测约 35 秒），装置休眠后就醒不来，用脉冲拉电流"保活"也没用（充电宝要的是持续电流）。所以省电模式、检查通过后提前休眠、充电宝保活、休眠测试这一整套都删了，装置插着适配器一直开着。现在用的是 5V 6A 适配器。
- **一阵一阵地重启、上传固件老是中断：先查供电。** 读写器盘存瞬时电流大（峰值 2A），再叠加 Wi-Fi 收发（开机取天气、上传固件、网页请求），电源或线带不动时 3.3V 会瞬间跌落，芯片从闪存取到错的指令。表现是：开机连上 Wi-Fi 后几秒内"中断看门狗"连环复位（`fw.reset`、`netLog` 里能看到）、崩溃位置每次都不一样、崩溃地址落在一条指令的中间、单独用读写器或单独用网络都正常。2026-11-24 换了一套电源后出现，查了一晚上，换回 5V 2A 适配器立刻恢复（最恶劣的测试从"每次重启崩 3~4 回"变成 0）。固件里的应对：取天气和上传固件期间读写器不发射。要用充电宝供电，必须选能持续输出 2A 的，线要短要粗，并在读写器的 5V 和 GND 之间就近并 470~1000µF 电容。
- **诊断开关**：`POST /api/restart?flags=N` 带着开关重启，开关存在 RTC 内存里，崩溃重启后还在，断电清零。1 不取天气，2 不点状态灯，4 不碰读写器，8 不画屏幕，16 不启动 mDNS/对时，32 已不用，64 不用串口，128/256 天气任务固定在核 1/核 0，512 天气放在主循环里取，1024 天气任务栈 16KB，2048 强制取天气，4096 关掉"取天气时读写器不发射"，8192 打开堆完整性探针。逐个关掉看哪一组稳定，就能把问题圈到某个子系统。
- **崩溃现场**：程序崩溃后芯片把现场存在 coredump 分区，下次开机固件读出摘要写进 `netLog`（任务名、出错地址、回溯地址）。地址用 `~/.platformio/packages/toolchain-xtensa-esp-elf/bin/xtensa-esp32s3-elf-addr2line -pfiaC -e firmware/.pio/build/esp32s3/firmware.elf 地址…` 对回源码行，要用同一次编译的 elf（日志里的 `elf=` 是它的 SHA-256 前 8 位）。
- **几个踩过的坑**（都已修）：网页服务器 `begin()` 之后再注册接口会和网络任务抢着改路由表，所以 `WebApp::begin()` 只注册、`start()` 才监听；`ESP.getSketchSize()` 每次都校验整个固件镜像（一两百毫秒，且不能并发调），只在开机算一次；两个 `Adafruit_NeoPixel` 对象用不同引脚时每次 `show()` 都卸载重装 RMT 驱动，单颗板载灯改用内核的 `rgbLedWrite()`。
- **S3 原生 USB 串口问题多**：没接主机时打印会阻塞主循环十几秒（灯"冻住"）。现在日志改走 UART0（`ARDUINO_USB_CDC_ON_BOOT=0`），不再用原生 USB 串口。排查类似问题用 `GET /api/state` 里的 `ledLog`（实际发给灯的帧）、`modeLog`（状态切换时刻）和 `loopMax`（主循环各段最大耗时）。

## 许可证

本项目的代码、接线图和外壳模型以 [MIT 许可证](LICENSE) 开源。固件依赖的第三方库（LovyanGFX、ESPAsyncWebServer、ArduinoJson 等）各自遵循它们自己的许可证。
