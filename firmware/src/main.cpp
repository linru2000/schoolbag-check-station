// 书包检查站 — ESP32 主程序
// 状态机：IDLE（待机轮询）→ CHECKING（4s 取并集）→ RESULT（实时刷新）→ IDLE；ENROLL（登记新书）
#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <time.h>
#include <set>
#include <string>
#include "BagCheck.h"
#include "Store.h"
#include "Reader.h"
#include "Indicator.h"
#include "WebApp.h"
#include "Weather.h"
#include "Screen.h"
#include "Version.h"
#include <esp_ota_ops.h>
#include <driver/gpio.h>
#include <sys/time.h>
#include <DNSServer.h>
#include <algorithm>
#include <stdarg.h>
#include <esp_system.h>
#include <esp_core_dump.h>
#include <esp_heap_caps.h>
#include <esp_rom_sys.h>
#include <rom/rtc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#ifndef RF_UART_RX
#define RF_UART_RX 16
#endif
#ifndef RF_UART_TX
#define RF_UART_TX 17
#endif

// 主循环任务的栈：Arduino 默认 8KB，这里给到 16KB 留余量（画屏幕时 LovyanGFX 会在栈上临时分配一整行像素）。
// 实测峰值约 3.7KB，余量看 /api/state 的 fw.stackFree。
SET_LOOP_TASK_STACK_SIZE(16 * 1024);
static volatile uint32_t loopStackFree = 0;   // 主循环栈历史最小剩余（字节）
// 固件大小只在开机时算一次。ESP.getSketchSize() 内部是 esp_image_verify()：把整个程序镜像（2MB 多）从闪存映射出来算一遍
// SHA-256，要一两百毫秒，而且它用的 bootloader_mmap 全局只有一份映射，不能两个任务同时调。以前放在 fillState() 里，
// 网页开着时主循环每 5 秒推一次状态、网页请求又在网络任务里取状态、上传固件结束时 Update.end() 还要再校验一次，
// 三处撞在一起就把闪存映射踩坏，表现为上传固件时随机崩溃（崩溃点每次不同：画屏幕、Wi-Fi 驱动收包…）。2026-11-24 查到。
static uint32_t fwSketchSize = 0;

static Store     store;
static Reader    reader;
static Indicator ind;
static WebApp    web;
static Weather   weather;
static Screen    screen;

enum Mode { M_IDLE, M_CHECKING, M_RESULT, M_ENROLL };
static const char* kModeName[] = {"idle", "checking", "result", "enroll"};

static Mode     mode = M_IDLE;
static uint32_t modeSince = 0;
static uint32_t checkStartMs = 0;   // 本次检查开始的时刻，结果态补读时取这之后读到的标签
static uint32_t checkFrames0 = 0, checkTags0 = 0;  // 检查开始时的模块统计，用于算本次盘存量
// 主循环卡顿监测：各段最大耗时（毫秒），用于排查灯"冻住"
struct LoopStats { uint32_t gap = 0, poll = 0, led = 0, web = 0, sm = 0, screen = 0, gapAt = 0; } loopStats;
static uint32_t lastLoopMs = 0;
struct ModeEvent { uint32_t ms; uint8_t mode; };
static ModeEvent modeLog[16]; static int modeLogHead = 0, modeLogCount = 0;
static uint32_t lastPoll = 0;
static uint32_t lastHeartbeat = 0;
static uint32_t lastReaderRetry = 0;
static uint32_t lastTimeProbe = 0;
static uint32_t lastRainProbe = 0;

static bag::CheckResult        result;
static bool                    haveResult = false;
static bool                    resultSynced = false;  // 这次结果算出来时时钟已对好（否则目标日可能是错的）
static std::set<std::string>   lastPresent;
static std::set<std::string>   enrollCandidates;
static uint32_t                enrollSince = 0;   // 这一轮登记（或重新扫描）开始的时刻
static bool                    timeSynced = false;
static bool                    wifiSta = false;

// ---------- 网络/电源事件日志 ----------
// 放在 RTC_NOINIT 内存里：崩溃重启、软件重启都不丢，断电才清。/api/state 的 netLog 能看到，
// 用来排查"换 Wi-Fi 后连不上""半夜没醒"这类当时看不到串口的问题。
struct PersistLog { uint32_t magic; uint16_t len; char buf[1400]; };
RTC_NOINIT_ATTR static PersistLog plog;
static const uint32_t PLOG_MAGIC = 0x4C4F4731;
static void nlog(const char* fmt, ...) {
  if (plog.magic != PLOG_MAGIC || plog.len > sizeof(plog.buf)) { plog.magic = PLOG_MAGIC; plog.len = 0; }
  char line[160];
  time_t t = time(nullptr);
  struct tm tm; localtime_r(&t, &tm);
  int n = snprintf(line, sizeof(line), "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
  va_list ap; va_start(ap, fmt);
  n += vsnprintf(line + n, sizeof(line) - n - 1, fmt, ap);
  va_end(ap);
  if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
  line[n++] = '\n';
  Serial.write((const uint8_t*)"[log] ", 6); Serial.write((const uint8_t*)line, n);
  while (plog.len + n > (int)sizeof(plog.buf)) {   // 满了：从头丢掉最旧的一行
    char* nl = (char*)memchr(plog.buf, '\n', plog.len);
    size_t drop = nl ? (size_t)(nl - plog.buf) + 1 : plog.len;
    memmove(plog.buf, plog.buf + drop, plog.len - drop);
    plog.len -= drop;
  }
  memcpy(plog.buf + plog.len, line, n);
  plog.len += n;
}
static const char* resetReasonName() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "上电";
    case ESP_RST_SW: return "软件重启";
    case ESP_RST_PANIC: return "程序崩溃";
    case ESP_RST_INT_WDT: return "中断看门狗";     // 关中断超过 300ms
    case ESP_RST_TASK_WDT: return "任务看门狗";   // 某个任务卡住超过 5 秒
    case ESP_RST_WDT: return "RTC看门狗";         // 系统级卡死；开机阶段出现多半是闪存读不对或供电不稳
    case ESP_RST_DEEPSLEEP: return "休眠唤醒";
    case ESP_RST_BROWNOUT: return "电压过低";
    case ESP_RST_EXT: return "复位键";
    case ESP_RST_USB: return "USB 复位";
    default: return "其他";
  }
}

// 诊断开关：POST /api/restart?flags=N 带着开关重启，用来排查"开机后一阵重启"是哪个子系统引起的。
// 放在 RTC_NOINIT 里，崩溃重启后开关还在（这样才能统计这个配置下的重启率），断电清零。
//   1 不取天气  2 不点状态灯  4 不碰读写器  8 不画屏幕  16 不启动 mDNS/SNTP  32（已不用）  64 不用 USB 串口
RTC_NOINIT_ATTR static uint32_t dbgMagic;
RTC_NOINIT_ATTR static uint32_t dbgFlagsRaw;
static uint32_t dbgFlags = 0;
static volatile int pendRestartFlags = -1;
static uint32_t dbgFlags_fwd() { return dbgFlags; }
enum { DBG_NO_WEATHER = 1, DBG_NO_LED = 2, DBG_NO_READER = 4, DBG_NO_SCREEN = 8, DBG_NO_MDNS_SNTP = 16, DBG_NO_PINS = 32,
       DBG_NO_SERIAL = 64, DBG_WX_CORE1 = 128, DBG_WX_CORE0 = 256, DBG_WX_INLINE = 512, DBG_WX_BIGSTACK = 1024,   // 1024：天气任务栈 16KB
       DBG_WX_FORCE = 2048,     // 2048：强制取天气（见 WEATHER_DEFAULT_ON）
       DBG_NO_EXCL = 4096,      // 4096：关掉"取天气时读写器不发射"的互斥，用来对照
       DBG_HEAP_PROBE = 8192, DBG_WX_FAIL = 16384 }; // 8192：打开堆完整性探针（每圈主循环检查 9 次，各关中断约 1ms，平时不要开）

// 供电吃紧时的保险：读写器盘存（瞬时电流大）和较重的网络活动（取天气、上传固件）同时进行，会让 3.3V 瞬间跌落，
// 芯片从闪存取到错的指令 → 随机崩溃、中断看门狗连环复位。2026-11-24 换了一套带不动峰值电流的电源后查了一晚上才定位到，
// 换回 5V 2A 适配器立刻恢复。固件里的应对：取天气和上传固件期间读写器不发射（见 netBusy）。
// 如果以后又遇到"一阵一阵重启"，先怀疑供电；可以把这里改成 0 临时关掉取天气，或用 POST /api/restart?flags=1 试。
#define WEATHER_DEFAULT_ON 1   // 128/256：天气任务固定在核 1 / 核 0   // 64：不初始化 USB 串口，所有日志打印都变成空操作

// 诊断：堆完整性探针。各处调 heapProbe(编号)，第一次发现堆坏了就把"上一个通过的探针 → 发现问题的探针"记进
// RTC 内存（崩溃重启后还在），下次开机写进日志。探针编号：1~9 主循环各段，20~26 天气任务，30~39 网络任务。
RTC_NOINIT_ATTR static uint32_t hpMagic;
RTC_NOINIT_ATTR static int32_t  hpBadAt, hpPrevOk, hpBadMs;
RTC_NOINIT_ATTR static int32_t  hpLast[3];     // 每个任务类别最近通过的探针：0 主循环 1 天气 2 网络
RTC_NOINIT_ATTR static int32_t  hpLastMs[3];   // 对应的时刻（开机后毫秒）
RTC_NOINIT_ATTR static int32_t  hpNowMs;       // 主循环最后一次还活着的时刻
static volatile bool hpTripped = false;
static uint32_t dbgFlags_fwd();
void heapProbe(int id) {
  if (!(dbgFlags_fwd() & 8192)) return;
  if (hpTripped) return;
  int cls = id >= 30 ? 2 : id >= 20 ? 1 : 0;
  if (heap_caps_check_integrity_all(false)) { hpLast[cls] = id; hpLastMs[cls] = (int32_t)millis(); if (cls == 0) hpNowMs = hpLastMs[0]; return; }
  hpTripped = true;
  hpMagic = 0x48505231; hpBadAt = id; hpPrevOk = hpLast[cls]; hpBadMs = (int32_t)millis();
}

// 上次如果是程序崩溃重启的，芯片会把现场存在 coredump 分区里：开机时读出摘要记进日志（任务名、出错地址、回溯），读完擦掉。
// 地址可以用 xtensa-esp32s3-elf-addr2line -e .pio/build/esp32s3/firmware.elf 对回源码行（要用同一次编译的 elf）。
static void reportLastCrash() {
  if (esp_core_dump_image_check() != ESP_OK) return;
  esp_core_dump_summary_t* sm = (esp_core_dump_summary_t*)calloc(1, sizeof(esp_core_dump_summary_t));
  if (sm && esp_core_dump_get_summary(sm) == ESP_OK) {
    char bt[120]; int n = 0; bt[0] = 0;
    for (uint32_t i = 0; i < sm->exc_bt_info.depth && i < 10 && n < (int)sizeof(bt) - 10; ++i)
      n += snprintf(bt + n, sizeof(bt) - n, " %08x", (unsigned)sm->exc_bt_info.bt[i]);
    nlog("上次崩溃 task=%s pc=%08x cause=%u vaddr=%08x elf=%.8s", sm->exc_task, (unsigned)sm->exc_pc,
         (unsigned)sm->ex_info.exc_cause, (unsigned)sm->ex_info.exc_vaddr, (const char*)sm->app_elf_sha256);
    nlog("回溯%s", bt);
  } else {
    nlog("上次崩溃：有现场但读不出摘要");
  }
  free(sm);
  esp_core_dump_image_erase();
}

// ---------- Wi-Fi：热点、试连、扫描 ----------
static const char* AP_SSID = "shubao-setup";   // 连不上任何已知 Wi-Fi 时自己开的热点
static const char* AP_PASS = "shubao123";
static DNSServer dns;
static bool     apOn = false;
static uint32_t apOffAt = 0;        // 非 0：到这个时刻关热点（连上新网络后留 60 秒给页面拿结果）
static uint32_t ipShowUntil = 0;    // 刚连上网：屏幕底部显示 IP 到这个时刻
static uint32_t noLinkSince = 0;
static uint32_t lastApRetry = 0;
static uint32_t apRetryStart = 0;   // 热点模式下这一次重连尝试开始的时刻，0 = 没在试
static size_t   apRetryIdx = 0;
// 网络任务和主循环共用的 Wi-Fi 数据，用互斥量保护
static SemaphoreHandle_t wifiMu = nullptr;
struct WifiShared {
  bool pendJoin = false;   String joinSsid, joinPass;
  bool pendForget = false; String forgetSsid;
  bool pendScan = false;   bool scanning = false; String scanJson = "[]"; uint32_t scanStart = 0;
  int  state = 0;          // 0 空闲 1 正在试连 2 连上了 3 失败
  String trySsid, error;
};
static WifiShared wsh;
struct WifiTrial { bool active = false; String ssid, pass, prev; uint32_t start = 0; };
static WifiTrial trial;
static String   restoreSsid;        // 试连失败后要退回的网络；连上后清空
static uint32_t restoreTryAt = 0;
static int      restoreTries = 0;
struct WifiLock { WifiLock() { if (wifiMu) xSemaphoreTake(wifiMu, portMAX_DELAY); } ~WifiLock() { if (wifiMu) xSemaphoreGive(wifiMu); } };

// 网页请求在异步网络任务里到达，只设标志，由主循环执行，避免跨任务改状态造成的竞争
enum PendingCmd { PC_NONE = 0, PC_CHECK, PC_ENROLL_START, PC_ENROLL_STOP, PC_CONFIG };
static volatile int pendingCmd = PC_NONE;

// ---------- 时间 ----------
static bag::DateTime nowDT() {
  time_t t = time(nullptr);
  struct tm tm;
  localtime_r(&t, &tm);
  bag::DateTime d;
  d.year = tm.tm_year + 1900; d.month = tm.tm_mon + 1; d.day = tm.tm_mday;
  d.hour = tm.tm_hour; d.minute = tm.tm_min; d.second = tm.tm_sec;
  d.weekday = tm.tm_wday;
  timeSynced = d.year >= 2024;
  return d;
}

// ---------- 天气 / 雨具 ----------
// 目标日算不算下雨天。rainMode: on 一律算、off 一律不算、auto 看预报（白天最大降水概率 ≥ rainProb；
// 接口没给概率就看白天降水量 ≥ 0.5mm）。known=false 表示 auto 模式下还没有那天的预报，按不下雨处理。
struct RainView { bool expected = false; bool known = false; bool hasDay = false; Weather::Day day; };
static RainView rainFor(const std::string& date) {
  RainView v;
  const Config& c = store.config;
  v.hasDay = weather.lookup(date, v.day);
  if (c.rainMode == "on")  { v.expected = true;  v.known = true; return v; }
  if (c.rainMode == "off") { v.expected = false; v.known = true; return v; }
  if (v.hasDay) {
    v.known = true;
    v.expected = v.day.prob >= 0 ? v.day.prob >= c.rainProb : v.day.mm >= 0.5f;
  }
  return v;
}
static bool rainExpectedNow(const bag::DateTime& now) {
  bag::Target tg = bag::computeTarget(now, store.config.cutoffHour, store.timetable, &store.overrides);
  return rainFor(tg.date).expected;
}

// ---------- 状态 ----------
static void runCheck(uint32_t windowMs) {
  std::set<std::string> present = reader.present(windowMs);
  bag::DateTime dt = nowDT();
  result = bag::check(store.books, store.timetable, store.overrides, dt, store.config.cutoffHour, present, rainExpectedNow(dt));
  haveResult = true;
  resultSynced = timeSynced;
  lastPresent = present;
}

static void showResult(bool withBeep) {
  bool missBook = false, missDaily = false;
  for (const auto& b : result.missing) { if (b.kind == "daily") missDaily = true; else missBook = true; }
  ind.showResult(missBook, missDaily, result.rainMissing);
  (void)withBeep;
  Serial.printf("[led] %s%s\n", (!missBook && !missDaily) ? "绿亮" : (missBook && !missDaily) ? "红闪+绿亮（缺书）"
                              : (!missBook && missDaily) ? "绿闪+红亮（缺日常物品）" : "红亮（书和日常物品都缺）",
                result.rainMissing ? " + 第5颗蓝闪（缺雨具）" : "");
  Serial.printf("[check] %s target=%s required=%u missing=%u extra=%u unknown=%u rain=%s\n",
                result.complete() ? "OK" : "MISSING", result.target.date.c_str(),
                (unsigned)result.required.size(), (unsigned)result.missing.size(),
                (unsigned)result.extra.size(), (unsigned)result.unknown.size(),
                !result.rainExpected ? "不下雨" : !result.rainNeeded ? "有雨但没登记雨具" : result.rainMissing ? "有雨，缺雨具" : "有雨，带了");
  for (const auto& b : result.missing) Serial.printf("[check]   缺: %s\n", b.name.c_str());
  if (result.rainMissing) Serial.println("[check]   缺: 雨具（任带一件）");
}

static void setMode(Mode m) {
  if (m != M_CHECKING && m != M_RESULT) reader.stopInventory();
  if (mode == m) return;
  mode = m;
  modeSince = millis();
  modeLog[modeLogHead] = ModeEvent{modeSince, (uint8_t)m};
  modeLogHead = (modeLogHead + 1) % 16; if (modeLogCount < 16) ++modeLogCount;
  lastPoll = 0;
  Serial.printf("[mode] → %s\n", kModeName[m]);
  if (m == M_CHECKING || m == M_ENROLL) nlog("→ %s", kModeName[m]);
  switch (m) {
    case M_IDLE:     ind.idle(); break;
    case M_CHECKING: ind.checking(); break;
    case M_ENROLL:   ind.enroll(); break;
    case M_RESULT:   break;  // showResult 已设置
  }
  web.pushState();
}

static void fillState(JsonObject o) {
  heapProbe(xTaskGetCurrentTaskHandle() == xTaskGetHandle("loopTask") ? 8 : 30);
  bag::DateTime now = nowDT();
  o["mode"] = kModeName[mode];
  o["time"] = bag::formatDateTime(now);
  o["timeSynced"] = timeSynced;
  o["uptime"] = millis() / 1000;
  {
    // 固件信息：网页"设置"页和 tools/ota.py 用它确认升级成功
    JsonObject f = o["fw"].to<JsonObject>();
    f["version"] = FW_VERSION;
    f["built"] = FW_BUILT;
    f["chip"] = ESP.getChipModel();
    f["flashSize"] = ESP.getFlashChipSize();
    f["sketchSize"] = fwSketchSize;   // 开机时算好的，见 fwSketchSize 的说明
    const esp_partition_t* run = esp_ota_get_running_partition();
    f["partition"] = run ? run->label : "?";
    f["ota"] = esp_ota_get_next_update_partition(nullptr) != nullptr;   // false = 分区表没有第二个 app 分区
    f["reset"] = resetReasonName();
    f["updating"] = web.updating();          // 正在接收固件（此时读写器不轮询）
    f["heap"] = ESP.getFreeHeap();          // 当前空闲内存
    f["heapMin"] = ESP.getMinFreeHeap();    // 开机以来的最低值，太低说明内存吃紧
    f["stackFree"] = loopStackFree;         // 主循环栈历史最小剩余字节，低于 1500 就该加大栈
    f["txPowerQ"] = (int)WiFi.getTxPower(); // Wi-Fi 发射功率，单位 0.25dBm
    f["wxStack"] = weather.stackSize();        // 天气任务的栈大小和实测最小剩余
    f["wxStackFree"] = weather.stackFreeMin();
  }

  // 没有检查结果时也给出目标日和需要的书（全部标记未装），页面可以先显示课表
  bag::CheckResult view = haveResult ? result
      : bag::check(store.books, store.timetable, store.overrides, now, store.config.cutoffHour, {}, rainExpectedNow(now));
  JsonObject t = o["target"].to<JsonObject>();
  t["date"] = view.target.date;
  t["weekday"] = view.target.weekday;
  t["label"] = view.target.label;
  t["daysAhead"] = view.target.daysAhead;

  JsonArray subj = o["subjects"].to<JsonArray>();
  for (const auto& s : view.subjects) subj.add(s);

  auto putBook = [](JsonObject bo, const bag::Book& b) {
    bo["epc"] = b.epc; bo["name"] = b.name; bo["subject"] = b.subject; bo["kind"] = b.kind;
  };
  JsonArray req = o["required"].to<JsonArray>();
  for (const auto& bs : view.required) {
    JsonObject bo = req.add<JsonObject>();
    putBook(bo, bs.book);
    bo["present"] = haveResult && bs.present;
  }
  JsonArray miss = o["missing"].to<JsonArray>();
  if (haveResult) for (const auto& b : view.missing) putBook(miss.add<JsonObject>(), b);
  JsonArray extra = o["extra"].to<JsonArray>();
  if (haveResult) for (const auto& b : view.extra) putBook(extra.add<JsonObject>(), b);
  JsonArray unk = o["unknown"].to<JsonArray>();
  if (haveResult) for (const auto& e : view.unknown) unk.add(e);
  o["complete"] = haveResult && view.complete();
  {
    // 雨具：expected 目标日算下雨天；needed 需要带（下雨且登记过雨具）；missing 检查后一件都没带
    JsonObject rn = o["rain"].to<JsonObject>();
    rn["expected"] = view.rainExpected;
    rn["needed"] = view.rainNeeded;
    rn["missing"] = haveResult && view.rainMissing;
    JsonArray gear = rn["gear"].to<JsonArray>();
    for (const auto& bs : view.rainGear) {
      JsonObject bo = gear.add<JsonObject>();
      putBook(bo, bs.book);
      bo["present"] = haveResult && bs.present;
    }
    // 目标日的天气预报（白天 6~18 点）
    RainView rv = rainFor(view.target.date);
    JsonObject w = o["weather"].to<JsonObject>();
    w["date"] = view.target.date;
    w["mode"] = store.config.rainMode;
    w["threshold"] = store.config.rainProb;
    w["known"] = rv.hasDay;
    if (rv.hasDay) {
      w["prob"] = rv.day.prob; w["mm"] = serialized(String(rv.day.mm, 1));
      if (!isnan(rv.day.tmin)) w["tmin"] = serialized(String(rv.day.tmin, 0));
      if (!isnan(rv.day.tmax)) w["tmax"] = serialized(String(rv.day.tmax, 0));
    }
    w["rain"] = rv.expected;
    if (weather.lastOkMs()) w["ageMin"] = (millis() - weather.lastOkMs()) / 60000;
    String werr = weather.lastError();
    if (!werr.isEmpty()) w["error"] = werr;
    // 取不到时：fetching = 还在重试（显示"获取中"），net = 失败后查到的网络状况，retryIn = 几秒后再试
    w["fetching"] = weather.fetching();
    if (weather.failCount() > 0) {
      w["fails"] = weather.failCount();
      String wnet = weather.netDiag();
      if (!wnet.isEmpty()) w["net"] = wnet;
      int ri = weather.retryInSec();
      if (ri >= 0) w["retryIn"] = ri;
    }
  }
  {
    std::set<std::string> bags = bag::bagEpcs(store.books);
    JsonObject bg = o["bag"].to<JsonObject>();
    bg["registered"] = !bags.empty();
    bool seen = false;
    for (const auto& e : bags) if (reader.lastSeenOf(e) && millis() - reader.lastSeenOf(e) < (uint32_t)store.config.presentWindowMs) seen = true;
    bg["present"] = seen;
  }

  {
    JsonObject sc = o["screen"].to<JsonObject>();
    sc["ok"] = screen.ok();
    sc["backlight"] = screen.backlight();
  }
  {
    JsonObject ls = o["loopMax"].to<JsonObject>();
    ls["gap"] = loopStats.gap; ls["gapAt"] = loopStats.gapAt; ls["poll"] = loopStats.poll;
    ls["led"] = loopStats.led; ls["web"] = loopStats.web; ls["sm"] = loopStats.sm; ls["screen"] = loopStats.screen;
  }
  {
    static const char* kPat[] = {"off", "spin", "pulse", "result", "test", "dark"};
    JsonArray ll = o["ledLog"].to<JsonArray>();
    for (int i = 0; i < ind.logCount(); ++i) {
      const Indicator::Event& ev = ind.logAt(i);
      char buf[48];
      snprintf(buf, sizeof(buf), "%lu %s %s%s%s%s", (unsigned long)ev.ms, ev.pattern < 6 ? kPat[ev.pattern] : "?",
               ev.g ? "G" : "-", ev.y ? "Y" : "-", ev.r ? "R" : "-", ev.b ? "B" : "-");
      ll.add(buf);
    }
    JsonArray ml = o["modeLog"].to<JsonArray>();
    for (int i = 0; i < modeLogCount; ++i) {
      const ModeEvent& ev = modeLog[(modeLogHead + 16 - modeLogCount + i) % 16];
      char buf[32];
      snprintf(buf, sizeof(buf), "%lu %s", (unsigned long)ev.ms, kModeName[ev.mode]);
      ml.add(buf);
    }
  }
  JsonObject r = o["reader"].to<JsonObject>();
  r["ok"] = reader.ok();
  r["fw"] = reader.firmware();
  r["type"] = reader.deviceType();
  r["power"] = reader.params().power;
  r["beep"] = reader.params().beep != 0;   // 模块回读的蜂鸣器开关
  r["frames"] = reader.rxFrames();
  r["lastTagAgo"] = reader.lastTagMillis() ? (long)((millis() - reader.lastTagMillis()) / 1000) : -1L;

  JsonObject e = o["enroll"].to<JsonObject>();
  e["active"] = (mode == M_ENROLL);
  JsonArray cand = e["candidates"].to<JsonArray>();
  for (const auto& c : enrollCandidates) cand.add(c);

  JsonObject n = o["net"].to<JsonObject>();
  n["sta"] = wifiSta;
  n["ip"] = wifiSta ? WiFi.localIP().toString() : WiFi.softAPIP().toString();
  n["rssi"] = wifiSta ? WiFi.RSSI() : 0;
  n["hostname"] = store.config.hostname;
  n["ap"] = apOn;
  n["wsClients"] = (int)web.clients();   // 有几个网页开着（WebSocket 连接数）
  n["ssid"] = wifiSta ? WiFi.SSID() : String(apOn ? AP_SSID : "");
  if (wifiSta) { n["bssid"] = WiFi.BSSIDstr(); n["channel"] = WiFi.channel(); }   // 连的是哪一个热点（同名的靠这个区分）

  {
    JsonArray nl = o["netLog"].to<JsonArray>();
    if (plog.magic == PLOG_MAGIC && plog.len <= sizeof(plog.buf)) {
      size_t st = 0;
      for (size_t i = 0; i < plog.len; ++i) if (plog.buf[i] == '\n') {
        // 只放合法的 UTF-8：日志万一被写坏，也不能让整个状态 JSON 解析不了
        String ln; ln.reserve(i - st);
        for (size_t k = st; k < i;) {
          uint8_t c = (uint8_t)plog.buf[k];
          size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
          bool okSeq = n > 0 && k + n <= i && c >= 0x20;
          for (size_t j = 1; okSeq && j < n; ++j) okSeq = ((uint8_t)plog.buf[k + j] & 0xC0) == 0x80;
          if (okSeq) { for (size_t j = 0; j < n; ++j) ln += plog.buf[k + j]; k += n; }
          else { ln += '?'; ++k; }
        }
        nl.add(ln);
        st = i + 1;
      }
    }
  }
}

// 书包识别：登记了 kind=bag 的标签就只认书包标签；没登记则任何标签都算
static uint32_t lastBagMillis() {
  std::set<std::string> bags = bag::bagEpcs(store.books);
  if (bags.empty()) return reader.lastTagMillis();
  uint32_t latest = 0;
  for (const auto& e : bags) { uint32_t t = reader.lastSeenOf(e); if (t > latest) latest = t; }
  return latest;
}
// 结果态判断"书包还在"：只要书包、课本、日常物品里任何一个登记过的标签还读得到就算在，
// 不会因为某几轮没读到书包标签本身就当成拿走了。
static uint32_t lastItemMillis() {
  if (store.books.empty()) return reader.lastTagMillis();
  uint32_t latest = 0;
  for (const auto& b : store.books) { uint32_t t = reader.lastSeenOf(b.epc); if (t > latest) latest = t; }
  return latest;
}
static bool bagSeenSince(uint32_t sinceMs) {
  uint32_t t = lastBagMillis();
  return t != 0 && t >= sinceMs;
}

// ---------- 圆屏 ----------
// 屏幕要画的内容，数据来源和 fillState() 一样
static ScreenView buildScreenView() {
  ScreenView v;
  bag::DateTime now = nowDT();
  v.mode = mode == M_CHECKING ? ScreenView::CHECKING : mode == M_RESULT ? ScreenView::RESULT
         : mode == M_ENROLL ? ScreenView::ENROLL : ScreenView::IDLE;
  snprintf(v.timeStr, sizeof(v.timeStr), "%02d:%02d", now.hour, now.minute);
  v.timeSynced = timeSynced;
  bag::Target tg = haveResult ? result.target
                              : bag::computeTarget(now, store.config.cutoffHour, store.timetable, &store.overrides);
  v.targetLabel = tg.label;
  RainView rv = rainFor(tg.date);
  v.wxKnown = rv.hasDay;
  v.wxFetching = !rv.hasDay && weather.fetching();
  v.rain = rv.expected;
  v.rainMode = store.config.rainMode.c_str();
  v.prob = rv.hasDay ? rv.day.prob : -1;
  v.tmin = rv.hasDay ? rv.day.tmin : NAN;
  v.tmax = rv.hasDay ? rv.day.tmax : NAN;
  v.haveResult = haveResult;
  if (haveResult) {
    v.complete = result.complete();
    for (const auto& b : result.missing) v.missing.push_back(b.name);
    v.rainNeeded = result.rainNeeded;
    v.rainMissing = result.rainMissing;
    for (const auto& bs : result.rainGear) v.rainGear.push_back(bs.book.name);
    v.requiredCount = (int)result.required.size();
    for (const auto& bs : result.required) if (bs.present) ++v.presentCount;
    if (result.rainNeeded && !result.rainMissing) ++v.presentCount;
  }
  v.enrollCandidates = (int)enrollCandidates.size();
  if (trial.active) v.netHint = std::string("正在连接 ") + trial.ssid.c_str();
  else if (apOn && !wifiSta) { v.apSsid = AP_SSID; v.apPass = AP_PASS; v.apIp = WiFi.softAPIP().toString().c_str(); }
  else if (wifiSta && (!timeSynced || (ipShowUntil && (int32_t)(ipShowUntil - millis()) > 0))) v.netHint = WiFi.localIP().toString().c_str();
  return v;
}

// 背光：待机且在夜间时段 → 熄屏；其余按设置亮度。时钟没对好不熄屏。
static void updateBacklight() {
  const Config& c = store.config;
  uint8_t pct = (uint8_t)c.screenBrightness;
  if (mode == M_IDLE && timeSynced && c.screenNightFrom != c.screenNightTo) {
    int h = nowDT().hour;
    bool night = c.screenNightFrom < c.screenNightTo ? (h >= c.screenNightFrom && h < c.screenNightTo)
                                                     : (h >= c.screenNightFrom || h < c.screenNightTo);
    if (night) pct = 0;
  }
  screen.setBacklight(pct);
}

// GET /api/screen.bmp：把屏幕当前画面渲染成 24 位 BMP（排查排版用，看不到实物屏也能看画面）。
// 渲染直接在网络任务里做（Screen::renderBandTo 内部有互斥量和单独的缓冲），一条带一条带地渲染、按字节输出，
// 不用 RESPONSE_TRY_AGAIN：这个库对"稍后再来"是靠轮询额度撑的，额度用完连接就会在 5 秒后被断掉。
static const int SHOT_BAND_PX = Screen::W * Screen::BAND_H;
static uint16_t* shotBuf = nullptr;         // 一条带 RGB565（第一次截图时分配，之后常驻）
static int  shotHave = -1;                  // 缓冲里现在是哪条带
static bool shotActive = false;
static void setupScreenshotRoute() {
  web.server().on("/api/screen.bmp", HTTP_GET, [](AsyncWebServerRequest* req) {
    if (!screen.ok()) { req->send(503, "application/json", "{\"error\":\"屏幕未就绪\"}"); return; }
    if (shotActive) { req->send(429, "application/json", "{\"error\":\"上一张还没传完\"}"); return; }
    if (!shotBuf) shotBuf = (uint16_t*)malloc(SHOT_BAND_PX * 2);
    if (!shotBuf) { req->send(500, "application/json", "{\"error\":\"内存不够\"}"); return; }
    shotActive = true; shotHave = -1;
    const size_t rowBytes = Screen::W * 3;
    const size_t total = 54 + rowBytes * Screen::H;
    AsyncWebServerResponse* res = req->beginResponse("image/bmp", total,
      [](uint8_t* buf, size_t maxLen, size_t index) -> size_t {
        size_t n = 0;
        if (index < 54) {
          uint8_t h[54] = {0};
          uint32_t fileSize = 54 + rowBytes * Screen::H;
          h[0] = 'B'; h[1] = 'M';
          memcpy(h + 2, &fileSize, 4);
          uint32_t off = 54; memcpy(h + 10, &off, 4);
          uint32_t dib = 40; memcpy(h + 14, &dib, 4);
          int32_t w = Screen::W, hh = -Screen::H;   // 负高度 = 从上到下
          memcpy(h + 18, &w, 4); memcpy(h + 22, &hh, 4);
          uint16_t planes = 1, bpp = 24; memcpy(h + 26, &planes, 2); memcpy(h + 28, &bpp, 2);
          uint32_t img = rowBytes * Screen::H; memcpy(h + 34, &img, 4);
          while (index + n < 54 && n < maxLen) { buf[n] = h[index + n]; ++n; }
          return n;
        }
        size_t byteIdx = index - 54;
        size_t pix = byteIdx / 3;
        int    ch  = (int)(byteIdx % 3);          // 0=B 1=G 2=R（BMP 像素顺序）
        int band = (int)(pix / SHOT_BAND_PX);
        if (band >= Screen::BANDS) { shotActive = false; return 0; }
        if (shotHave != band) {
          if (!screen.renderBandTo(shotBuf, band)) { shotActive = false; return 0; }
          shotHave = band;
        }
        size_t inBand = pix - (size_t)band * SHOT_BAND_PX;
        while (inBand < (size_t)SHOT_BAND_PX && n < maxLen) {
          uint16_t c = shotBuf[inBand];
          uint8_t rgb[3] = {(uint8_t)((c & 0x1F) << 3), (uint8_t)(((c >> 5) & 0x3F) << 2), (uint8_t)(((c >> 11) & 0x1F) << 3)};
          buf[n++] = rgb[ch];
          if (++ch == 3) { ch = 0; ++inBand; }
        }
        return n;
      });
    res->addHeader("Cache-Control", "no-store");
    req->onDisconnect([] { shotActive = false; });
    req->send(res);
  });
}

// ---------- 动作 ----------
static void startCheck() {
  haveResult = false;
  setMode(M_CHECKING);
  checkFrames0 = reader.tagFrames();
  checkTags0 = reader.tagsTotal();
  if (store.config.continuousCheck && reader.ok()) reader.startInventory();
}

// 开始登记，也用作"重新扫描"：已经在登记中再调一次，就清空候选、从现在起重新计时。
// 只认这一刻之后读到的标签：之前刚拿走的东西、待机轮询时碰巧读到的标签不会混进候选。
static void startEnroll() {
  enrollCandidates.clear();
  enrollSince = millis() + 300;   // 多留 0.3 秒：点之前发出的那次盘存，回包可能这时才到
  if (mode == M_ENROLL) { lastPoll = 0; nlog("登记：重新扫描"); web.pushState(); }
  else setMode(M_ENROLL);
}

static void stopEnroll() {
  if (mode == M_ENROLL) setMode(M_IDLE);
}

static void applyConfig() {
  static double lastLat = 1000, lastLon = 1000;
  if (store.config.lat != lastLat || store.config.lon != lastLon) {
    if (lastLat < 999) weather.refreshNow();   // 改了位置，重新取预报
    lastLat = store.config.lat; lastLon = store.config.lon;
  }
  ind.setBrightness((uint8_t)store.config.ledBrightness);
  static int lastRot = -1;
  if (store.config.screenRotation != lastRot) { lastRot = store.config.screenRotation; screen.setRotation(lastRot); }
  updateBacklight();
  if (reader.ok() && (reader.params().power != store.config.power ||
                      (reader.params().beep != 0) != store.config.readerBeep)) {
    reader.configure((uint8_t)store.config.power, store.config.readerBeep);
  }
}

// ---------- 网络 ----------
static const char* wifiStatusName(wl_status_t st) {
  switch (st) {
    case WL_NO_SSID_AVAIL:  return "找不到这个 SSID（名字错、或路由器只开了 5GHz）";
    case WL_CONNECT_FAILED: return "连接被拒绝（多半是密码错）";
    case WL_CONNECTION_LOST: return "连接丢失";
    case WL_DISCONNECTED:   return "未连接（超时，可能密码错或信号差）";
    case WL_IDLE_STATUS:    return "空闲";
    default:                return "其他";
  }
}

static void wifiScan() {
  Serial.println("[net] scanning...");
  int n = WiFi.scanNetworks(false, true);
  if (n <= 0) { Serial.printf("[net] scan result %d\n", n); return; }
  Serial.printf("[net] %d networks (ESP32 只能连 2.4GHz，即信道 1~14):\n", n);
  for (int i = 0; i < n; ++i) {
    Serial.printf("  %-28s ch%-3d %4d dBm %s\n", WiFi.SSID(i).isEmpty() ? "<隐藏>" : WiFi.SSID(i).c_str(),
                  (int)WiFi.channel(i), (int)WiFi.RSSI(i), WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "open" : "加密");
  }
  WiFi.scanDelete();
}

static void startAp() {
  if (apOn) return;
  WiFi.mode(WIFI_AP_STA);            // 同时保留 STA：热点开着也能扫描、试连
  WiFi.softAP(AP_SSID, AP_PASS);
  delay(100);
  dns.setErrorReplyCode(DNSReplyCode::NoError);
  dns.start(53, "*", WiFi.softAPIP());   // 强制门户：所有域名都指向自己
  apOn = true;
  apOffAt = 0;
  web.setCaptive(true);
  nlog("热点 %s 已开", AP_SSID);
}

static void stopAp() {
  if (!apOn) return;
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  apOn = false;
  apOffAt = 0;
  web.setCaptive(false);
  nlog("热点已关");
}

// 只在开机时启动一次：mDNS 自己会跟着网络接口上下线，换网络后不用重启它。
// 2026-11-24：早先的写法每次连上网都先 MDNS.end() 再 begin()（开机第一次是对没启动过的 mDNS 调 end），那一版固件
// 一上传固件就崩（主循环画屏幕时指针是垃圾值，像堆被写坏）；改成只启动一次后再没出现。
static void startMdns() {
  static bool started = false;
  if (started) return;
  started = true;
  if (MDNS.begin(store.config.hostname.c_str())) {
    MDNS.addService("http", "tcp", 80);
    Serial.printf("[net] mDNS http://%s.local\n", store.config.hostname.c_str());
  }
}

static void onStaConnected() {
  const Config& c = store.config;
  wifiSta = true;
  noLinkSince = 0;
  nlog("已连上 %s IP %s", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
  restoreSsid = ""; restoreTries = 0;
  static bool sntpStarted = false;
  if (!sntpStarted && !(dbgFlags & DBG_NO_MDNS_SNTP)) { sntpStarted = true; configTzTime(c.tz.c_str(), c.ntp.c_str(), "pool.ntp.org"); }   // SNTP 也只启动一次，它自己会重试
  if (!(dbgFlags & DBG_NO_MDNS_SNTP)) startMdns();
  ipShowUntil = millis() + 30000; if (!ipShowUntil) ipShowUntil = 1;
  weather.refreshNow();
}

// 开机：在记住的网络里挑一个连。记了不止一个就先扫描，按信号强弱依次试。
static bool connectKnown() {
  const auto& nets = store.config.wifiNets;
  if (nets.empty()) return false;
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  std::vector<size_t> order;
  if (nets.size() == 1) {
    order.push_back(0);
  } else {
    int n = WiFi.scanNetworks(false, false);
    std::vector<std::pair<int, size_t>> seen;
    for (size_t i = 0; i < nets.size(); ++i) {
      int best = -999;
      for (int k = 0; k < n; ++k) if (WiFi.SSID(k) == nets[i].ssid && WiFi.RSSI(k) > best) best = WiFi.RSSI(k);
      if (best > -999) seen.push_back({-best, i});
    }
    WiFi.scanDelete();
    std::sort(seen.begin(), seen.end());
    for (const auto& pr : seen) order.push_back(pr.second);
    if (order.empty()) for (size_t i = 0; i < nets.size(); ++i) order.push_back(i);   // 一个都没扫到（隐藏网络等）：按顺序都试试
  }
  for (size_t idx : order) {
    Serial.printf("[net] connecting to %s", nets[idx].ssid.c_str());
    WiFi.begin(nets[idx].ssid.c_str(), nets[idx].pass.c_str());
    uint32_t t0 = millis(), limit = order.size() == 1 ? 20000 : 12000;
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < limit) {
      delay(100);
      ind.loop();
      screen.loop();
    }
    Serial.println();
    if (WiFi.status() == WL_CONNECTED) return true;
    Serial.printf("[net] connect failed, status=%d (%s)\n", (int)WiFi.status(), wifiStatusName(WiFi.status()));
    WiFi.disconnect();
    delay(100);
  }
  return false;
}

static void setupNetwork() {
  WiFi.persistent(false);
  WiFi.setHostname(store.config.hostname.c_str());
  // 同名热点有好几个时（Mesh、多个路由器同一个名字），连信号最强的那个。默认是"快速扫描"：扫到第一个就连，
  // 连上的可能是最远的那个（实测家里两个同名热点一个 -31dBm、一个 -80dBm，重启后连哪个全凭运气），
  // 信号差时上传固件大量失败、Wi-Fi 重传多也更费电。改成扫完所有信道再按信号排序。代价是连接多花 1~2 秒。
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  if (connectKnown()) onStaConnected();
  else { nlog("开机连不上已知网络"); startAp(); startMdns(); }
}

// 主循环里每圈调：强制门户的 DNS、网页发来的 Wi-Fi 请求、试连新网络、掉线后开热点
static void wifiTick(uint32_t now) {
  if (apOn) dns.processNextRequest();

  bool join = false, forget = false, scan = false;
  String js, jp, fs;
  {
    WifiLock lk;
    if (wsh.pendJoin) { join = true; js = wsh.joinSsid; jp = wsh.joinPass; wsh.pendJoin = false; wsh.joinPass = ""; wsh.state = 1; wsh.trySsid = js; wsh.error = ""; }
    if (wsh.pendForget) { forget = true; fs = wsh.forgetSsid; wsh.pendForget = false; }
    if (wsh.pendScan && !wsh.scanning && !trial.active && !join) { scan = true; wsh.pendScan = false; wsh.scanning = true; wsh.scanStart = now; }
  }
  if (forget) {
    bool changed;
    { WifiLock lk; changed = store.config.forgetWifi(fs); }
    if (changed) { store.saveConfig(); Serial.printf("[net] 已忘记 %s\n", fs.c_str()); }
  }
  if (scan) WiFi.scanNetworks(true, false);   // 异步扫描，结果在下面收
  {
    bool scanning; uint32_t st0;
    { WifiLock lk; scanning = wsh.scanning; st0 = wsh.scanStart; }
    if (scanning) {
      int n = WiFi.scanComplete();
      if (n >= 0) {
        // 同名的只留信号最强的，按信号排序
        std::vector<std::pair<int, int>> best;   // (-rssi, 下标)
        for (int i = 0; i < n; ++i) {
          if (WiFi.SSID(i).isEmpty()) continue;
          bool dup = false;
          for (auto& b : best) if (WiFi.SSID(b.second) == WiFi.SSID(i)) { dup = true; if (-WiFi.RSSI(i) < b.first) b = {-WiFi.RSSI(i), i}; }
          if (!dup) best.push_back({-WiFi.RSSI(i), i});
        }
        std::sort(best.begin(), best.end());
        JsonDocument doc;
        JsonArray arr = doc.to<JsonArray>();
        for (size_t k = 0; k < best.size() && k < 20; ++k) {
          JsonObject o = arr.add<JsonObject>();
          o["ssid"] = WiFi.SSID(best[k].second);
          o["rssi"] = -best[k].first;
          o["open"] = WiFi.encryptionType(best[k].second) == WIFI_AUTH_OPEN;
        }
        String out;
        serializeJson(doc, out);
        WiFi.scanDelete();
        WifiLock lk; wsh.scanJson = out; wsh.scanning = false;
      } else if (n == WIFI_SCAN_FAILED && now - st0 > 12000) {
        WifiLock lk; wsh.scanning = false;
      }
    }
  }

  if (join) {
    trial.active = true; trial.ssid = js; trial.pass = jp; trial.start = now;
    trial.prev = WiFi.status() == WL_CONNECTED ? WiFi.SSID() : String();
    nlog("试连 %s（原来 %s）", js.c_str(), trial.prev.isEmpty() ? "无" : trial.prev.c_str());
    wifiSta = false;
    restoreSsid = "";
    WiFi.setAutoReconnect(false);   // 试连期间不要库自己反复重连，否则失败后切回原网络时会被"正在连接"挡住
    WiFi.disconnect();
    delay(200);
    wl_status_t r = WiFi.begin(js.c_str(), jp.c_str());
    nlog("begin → %d", (int)r);
  }

  bool up = WiFi.status() == WL_CONNECTED;
  if (trial.active) {
    uint32_t el = now - trial.start;
    wl_status_t st = WiFi.status();
    if (el > 1500 && up && WiFi.SSID() == trial.ssid) {
      // 连上了才保存：先试后存
      { WifiLock lk; store.config.rememberWifi(trial.ssid, trial.pass); wsh.state = 2; }
      store.saveConfig();
      trial.active = false; trial.pass = "";
      WiFi.setAutoReconnect(true);
      onStaConnected();
      if (apOn) { apOffAt = now + 60000; if (!apOffAt) apOffAt = 1; }
    } else if (el > 15000 || (el > 6000 && (st == WL_NO_SSID_AVAIL || st == WL_CONNECT_FAILED))) {
      String err = st == WL_NO_SSID_AVAIL ? "找不到这个网络（名字不对，或者它只有 5GHz）" : "连不上，多半是密码不对";
      nlog("试连 %s 失败 status=%d 用时 %lu ms", trial.ssid.c_str(), (int)st, (unsigned long)el);
      { WifiLock lk; wsh.state = 3; wsh.error = err; }
      WiFi.disconnect();
      trial.active = false; trial.pass = "";
      restoreSsid = trial.prev;   // 退回原来的网络：交给下面的 restore 逻辑，连不上会反复试
      restoreTryAt = 0; restoreTries = 0;
      noLinkSince = now ? now : 1;
    }
  } else if (up) {
    if (!wifiSta) { onStaConnected(); if (apOn) { apOffAt = now + 60000; if (!apOffAt) apOffAt = 1; } }
    noLinkSince = 0;
    apRetryStart = 0;
  } else {
    if (wifiSta) nlog("Wi-Fi 掉线 status=%d", (int)WiFi.status());
    wifiSta = false;
    if (!noLinkSince) noLinkSince = now ? now : 1;
    const auto& nets = store.config.wifiNets;
    if (!restoreSsid.isEmpty() && !apOn && (!restoreTryAt || now - restoreTryAt > 9000)) {
      const WifiNet* prev = store.config.findWifi(restoreSsid);
      if (!prev) restoreSsid = "";
      else {
        restoreTryAt = now ? now : 1;
        WiFi.disconnect();
        delay(200);
        if (restoreTries > 0) { WiFi.mode(WIFI_OFF); delay(200); WiFi.mode(WIFI_STA); delay(100); }   // 第一次没成：把 STA 整个重启一遍再连
        WiFi.setAutoReconnect(true);
        wl_status_t r = WiFi.begin(prev->ssid.c_str(), prev->pass.c_str());
        nlog("退回 %s 第 %d 次 begin → %d", prev->ssid.c_str(), restoreTries + 1, (int)r);
        ++restoreTries;
      }
    }
    if (!apOn && now - noLinkSince > 45000) {   // 掉线 45 秒还没回来：开热点让人能进来改
      // STA 一直自动重连会让热点很不稳（它要不停换信道扫描），所以开热点时先停掉，改成下面的定时重试
      nlog("45 秒没连上，开热点");
      restoreSsid = "";
      WiFi.disconnect();
      startAp();
      lastApRetry = now;
    }
    if (apOn && apRetryStart && now - apRetryStart > 15000) { WiFi.disconnect(); apRetryStart = 0; }   // 这次没连上，停手，别拖累热点
    if (apOn && !apRetryStart && !nets.empty() && now - lastApRetry > 180000 && WiFi.softAPgetStationNum() == 0) {
      // 热点开着、没人连：每 3 分钟轮流试一个记住的网络 15 秒（路由器可能只是重启了）
      lastApRetry = now;
      apRetryStart = now ? now : 1;
      const WifiNet& nt = nets[apRetryIdx++ % nets.size()];
      wl_status_t r = WiFi.begin(nt.ssid.c_str(), nt.pass.c_str());
      nlog("热点模式重试 %s begin → %d", nt.ssid.c_str(), (int)r);
    }
  }
  if (apOn && apOffAt && up && (int32_t)(now - apOffAt) >= 0) stopAp();
}

// /api/wifi、/api/wifi/scan、/api/time。密码只从 POST 表单体里收，任何接口都不返回密码。
static void setupNetRoutes() {
  auto json = [](AsyncWebServerRequest* req, const JsonDocument& doc, int code = 200) {
    String out; serializeJson(doc, out);
    req->send(code, "application/json; charset=utf-8", out);
  };
  // 注意顺序：/api/wifi 会连 /api/wifi/scan 一起匹配，所以 scan 先注册
  web.server().on("/api/wifi/scan", HTTP_GET, [](AsyncWebServerRequest* req) {
    WifiLock lk;
    if (req->hasParam("start") && !wsh.scanning) wsh.pendScan = true;
    String out = String("{\"scanning\":") + ((wsh.scanning || wsh.pendScan) ? "true" : "false") + ",\"networks\":" + wsh.scanJson + "}";
    req->send(200, "application/json; charset=utf-8", out);
  });
  web.server().on("/api/wifi", HTTP_GET, [json](AsyncWebServerRequest* req) {
    JsonDocument doc;
    bool up = WiFi.status() == WL_CONNECTED;
    doc["mode"] = up ? "sta" : (apOn ? "ap" : "none");
    doc["ssid"] = up ? WiFi.SSID() : String();
    doc["ip"] = up ? WiFi.localIP().toString() : WiFi.softAPIP().toString();
    doc["rssi"] = up ? WiFi.RSSI() : 0;
    if (up) { doc["bssid"] = WiFi.BSSIDstr(); doc["channel"] = WiFi.channel(); }
    doc["ap"] = apOn;
    doc["apSsid"] = AP_SSID;
    doc["hostname"] = store.config.hostname;
    static const char* kState[] = {"idle", "connecting", "ok", "failed"};
    WifiLock lk;
    doc["state"] = kState[wsh.state & 3];
    doc["trySsid"] = wsh.trySsid;
    doc["error"] = wsh.error;
    JsonArray saved = doc["saved"].to<JsonArray>();
    for (const auto& n : store.config.wifiNets) saved.add(n.ssid);
    json(req, doc);
  });
  web.server().on("/api/wifi", HTTP_POST, [json](AsyncWebServerRequest* req) {
    JsonDocument doc;
    String ssid = req->hasParam("ssid", true) ? req->getParam("ssid", true)->value() : String();
    String pass = req->hasParam("pass", true) ? req->getParam("pass", true)->value() : String();
    if (ssid.isEmpty() || ssid.length() > 32) { doc["error"] = "网络名称不能为空"; json(req, doc, 400); return; }
    if (!pass.isEmpty() && (pass.length() < 8 || pass.length() > 63)) { doc["error"] = "密码要 8~63 位（没有密码就留空）"; json(req, doc, 400); return; }
    WifiLock lk;
    if (wsh.state == 1 || wsh.pendJoin) { doc["error"] = "正在连接，稍等"; json(req, doc, 409); return; }
    wsh.joinSsid = ssid; wsh.joinPass = pass; wsh.pendJoin = true;
    doc["ok"] = true;
    json(req, doc);
  });
  web.server().on("/api/wifi", HTTP_DELETE, [json](AsyncWebServerRequest* req) {
    JsonDocument doc;
    if (!req->hasParam("ssid")) { doc["error"] = "缺少 ssid"; json(req, doc, 400); return; }
    WifiLock lk;
    wsh.forgetSsid = req->getParam("ssid")->value(); wsh.pendForget = true;
    doc["ok"] = true;
    json(req, doc);
  });
  // 热点模式下没有外网对不了时：网页把手机的时间发过来
  web.server().on("/api/time", HTTP_POST, [json](AsyncWebServerRequest* req) {
    JsonDocument doc;
    long long epoch = req->hasParam("epoch") ? atoll(req->getParam("epoch")->value().c_str()) : 0;
    if (epoch < 1700000000LL) { doc["error"] = "epoch 不对"; json(req, doc, 400); return; }
    if (timeSynced && wifiSta) { doc["ok"] = true; doc["ignored"] = true; json(req, doc); return; }   // 能联网对时就不用手机的
    struct timeval tv = {(time_t)epoch, 0};
    settimeofday(&tv, nullptr);
    doc["ok"] = true;
    json(req, doc);
  });
  // 排查用：临时改 Wi-Fi 发射功率（单位 0.25dBm，8~78），重启后恢复默认。用来判断上传固件时崩溃是不是供电吃紧
  web.server().on("/api/txpower", HTTP_POST, [json](AsyncWebServerRequest* req) {
    JsonDocument doc;
    int v = req->hasParam("q") ? req->getParam("q")->value().toInt() : 0;
    if (v < 8 || v > 84) { doc["error"] = "q 要在 8~84 之间（单位 0.25dBm）"; json(req, doc, 400); return; }
    doc["ok"] = WiFi.setTxPower((wifi_power_t)v);
    doc["txPowerQ"] = (int)WiFi.getTxPower();
    json(req, doc);
  });
  // 重启（可带诊断开关，见 dbgFlags 的说明；不带参数 = 普通重启）
  web.server().on("/api/restart", HTTP_POST, [json](AsyncWebServerRequest* req) {
    JsonDocument doc;
    int fl = req->hasParam("flags") ? req->getParam("flags")->value().toInt() : 0;
    if (fl < 0 || fl > 32767) { doc["error"] = "flags 要在 0~32767 之间"; json(req, doc, 400); return; }
    pendRestartFlags = fl;
    doc["ok"] = true; doc["flags"] = fl;
    json(req, doc);
  });
}

// ---------- 串口调试命令 ----------
static void handleSerialCommand() {
  if (dbgFlags & DBG_NO_SERIAL) return;
  while (Serial.available() > 0) {   // > 0：有的串口实现没初始化时返回 -1，直接当条件会死循环
    char ch = (char)Serial.read();
    switch (ch) {
      case 'c': Serial.println("[cmd] check"); startCheck(); break;
      case 'e': Serial.println("[cmd] enroll"); startEnroll(); break;
      case 'i': Serial.println("[cmd] idle"); ind.stopSelfTest(); setMode(M_IDLE); ind.idle(); break;
      case 'x': ind.stopSelfTest(); break;
      case 'o': Serial.println("[cmd] LED all off (hold)"); ind.allOff(); break;
      case 'W': {
        Serial.println("[cmd] Wi-Fi OFF for 20s");
        WiFi.disconnect(true, false);
        WiFi.mode(WIFI_OFF);
        uint32_t t0 = millis();
        while (millis() - t0 < 20000) { ind.loop(); delay(5); }
        WiFi.mode(WIFI_STA);
        if (!store.config.wifiNets.empty()) WiFi.begin(store.config.wifiNets[0].ssid.c_str(), store.config.wifiNets[0].pass.c_str());
        Serial.println("[cmd] Wi-Fi back on");
        break;
      }
      case 'p': {
        auto p = reader.present(5000);
        Serial.printf("[cmd] present(5s)=%u dropped=%u frames=%u tagFrames=%u tags=%u maxPerFrame=%u\n", (unsigned)p.size(), (unsigned)reader.droppedBytes(),
                      (unsigned)reader.rxFrames(), (unsigned)reader.tagFrames(), (unsigned)reader.tagsTotal(), reader.maxTagsPerFrame());
        for (const auto& e : p) Serial.printf("  %s\n", e.c_str());
        break;
      }
      case 's': { String s; JsonDocument d; fillState(d.to<JsonObject>()); serializeJsonPretty(d, Serial); Serial.println(); break; }
      case 'w': wifiScan(); break;
      case 'l': ind.selfTest(); break;
      case 'h': Serial.println("c=check e=enroll i=idle p=present s=state w=wifi-scan l=led-test x=stop-led-test o=led-off W=wifi-off-20s"); break;
      default: break;
    }
  }
}

// ---------- Arduino ----------
void setup() {
  dbgFlags = (dbgMagic == 0x44424731 && esp_reset_reason() != ESP_RST_POWERON) ? dbgFlagsRaw : 0;
  wifiMu = xSemaphoreCreateMutex();
  if (!(dbgFlags & DBG_NO_SERIAL)) Serial.begin(115200);
#if ARDUINO_USB_MODE == 1 && ARDUINO_USB_CDC_ON_BOOT == 1
  // S3 原生 USB 串口：没人读端口时每个字节都会等 tx 超时（默认 100ms），一行日志能把主循环卡住十几秒，
  // 灯就会"冻"在当前帧。改成不等待：缓冲满就丢日志，不影响功能。
  Serial.setTxTimeoutMs(0);
#endif
  delay(200);
  Serial.println("\n[boot] 书包检查站");
  Serial.printf("[boot] 固件 %s，编译于 %s\n", FW_VERSION, FW_BUILT);
  fwSketchSize = ESP.getSketchSize();   // 只在这里算一次，此时还没有别的任务
  store.begin();
  setenv("TZ", store.config.tz.c_str(), 1);
  tzset();
  {
    nlog("开机 %s 原因 %s rom=%d,%d dbg=%u", FW_BUILT + 11, resetReasonName(),
         (int)rtc_get_reset_reason(0), (int)rtc_get_reset_reason(1), (unsigned)dbgFlags);
    reportLastCrash();
    if (hpMagic == 0x48505231) {
      nlog("堆探针：在 %d 发现堆坏（同任务上一个通过的是 %d，开机后 %d ms；各任务最后通过 主%d 天气%d 网络%d）",
           (int)hpBadAt, (int)hpPrevOk, (int)hpBadMs, (int)hpLast[0], (int)hpLast[1], (int)hpLast[2]);
    }
    if (esp_reset_reason() != ESP_RST_POWERON && (dbgFlags & DBG_HEAP_PROBE))
      nlog("上次运行到：主循环探针%d@%dms 天气%d@%dms 网络%d@%dms", (int)hpLast[0], (int)hpLastMs[0], (int)hpLast[1], (int)hpLastMs[1], (int)hpLast[2], (int)hpLastMs[2]);
    hpMagic = 0; hpLast[0] = hpLast[1] = hpLast[2] = 0; hpLastMs[0] = hpLastMs[1] = hpLastMs[2] = 0;
  }
  // S3 开发板板载 WS2812（DevKitC-1 v1.0 在 GPIO48，v1.1 在 GPIO38）：数据脚悬空会被 Wi-Fi 噪声触发乱闪，固定拉低
#ifdef ONBOARD_RGB_PINS
  { const int pins[] = {ONBOARD_RGB_PINS}; for (int p : pins) { if (p != LED_PIN) { pinMode(p, OUTPUT); digitalWrite(p, LOW); } } }
#endif
  ind.setMuted(dbgFlags & DBG_NO_LED);
  ind.begin((uint8_t)store.config.ledBrightness);
  ind.checking();
  if (!(dbgFlags & DBG_NO_SCREEN)) screen.begin(store.config.screenRotation);
  screen.setBacklight((uint8_t)store.config.screenBrightness);
  { ScreenView v; v.mode = ScreenView::CHECKING; screen.show(v); }   // 开机先转圈

  if (!(dbgFlags & DBG_NO_READER)) {
    reader.begin(Serial2, RF_UART_RX, RF_UART_TX);
    if (reader.handshake()) reader.configure((uint8_t)store.config.power, store.config.readerBeep);
    else Serial.println("[reader] 模块未响应，将定期重试");
  }

  setupNetwork();

  WebApp::Hooks hooks;
  hooks.fillState = fillState;
  hooks.onCheck = [] { pendingCmd = PC_CHECK; };
  hooks.onEnrollStart = [] { pendingCmd = PC_ENROLL_START; };
  hooks.onEnrollStop = [] { pendingCmd = PC_ENROLL_STOP; };
  hooks.onConfigChanged = [] { pendingCmd = PC_CONFIG; };
  web.begin(store, hooks);
  setupScreenshotRoute();
  setupNetRoutes();
  if (apOn) web.setCaptive(true);
  web.start();   // 所有接口都注册完了才开始监听（见 WebApp.h 的说明）
  weather.begin();
  weather.setTaskCore((dbgFlags & DBG_WX_CORE1) ? 1 : (dbgFlags & DBG_WX_CORE0) ? 0 : -1);
  weather.setInline(dbgFlags & DBG_WX_INLINE);
  weather.setTestFail(dbgFlags & DBG_WX_FAIL);
  if (dbgFlags & DBG_WX_BIGSTACK) weather.setStackSize(16384);
  applyConfig();

  setMode(M_IDLE);
  // mode 的初值就是 M_IDLE，上面的 setMode 会因为"状态没变"直接返回，开机时设的"检查中黄闪"就一直闪到第一次检查。
  // 这里明确切回待机显示。
  ind.idle();
}

void loop() {
  heapProbe(1);
  uint32_t t0 = millis();
  if (lastLoopMs && t0 - lastLoopMs > loopStats.gap) { loopStats.gap = t0 - lastLoopMs; loopStats.gapAt = t0 / 1000; }
  if (lastLoopMs && t0 - lastLoopMs > 150) Serial.printf("[loop] stall %lu ms\n", (unsigned long)(t0 - lastLoopMs));
  if (!(dbgFlags & DBG_NO_READER)) reader.poll();
  heapProbe(2);
  uint32_t t1 = millis(); if (t1 - t0 > loopStats.poll) loopStats.poll = t1 - t0;
  ind.loop();
  heapProbe(3);
  uint32_t t2 = millis(); if (t2 - t1 > loopStats.led) loopStats.led = t2 - t1;
  web.loop();
  heapProbe(4);
  wifiTick(millis());
  heapProbe(5);
  if (!web.updating() && mode == M_IDLE && !(dbgFlags & DBG_NO_WEATHER) && (WEATHER_DEFAULT_ON || (dbgFlags & DBG_WX_FORCE))) weather.loop(wifiSta && WiFi.status() == WL_CONNECTED, store.config.lat, store.config.lon);
  {
    // 天气每完成一次尝试：第一次失败、放慢重试、失败后又取到了，各记一行日志，并让网页立刻刷新
    static uint32_t wxSeq = 0; static int wxPrevFails = 0;
    uint32_t sq = weather.eventSeq();
    if (sq != wxSeq) {
      wxSeq = sq;
      int fc = weather.failCount();
      if (fc == 1) nlog("天气取不到：%s；%s；10 秒后重试", weather.lastError().c_str(), weather.netDiag().c_str());
      else if (fc == Weather::FAST_RETRIES + 1) nlog("天气连续 %d 次取不到（%s），改为 2 分钟重试", fc, weather.netDiag().c_str());
      else if (fc == 0 && wxPrevFails > 0) nlog("天气取到了（之前失败 %d 次）", wxPrevFails);
      wxPrevFails = fc;
      web.pushState();
    }
  }
  { static uint32_t lastStackCheck = 0; uint32_t tp = millis(); if (tp - lastStackCheck >= 1000) { lastStackCheck = tp; loopStackFree = uxTaskGetStackHighWaterMark(nullptr); } }
  {
    uint32_t t3 = millis();
    static uint32_t lastView = 0;
    if (t3 - lastView >= 200) { lastView = t3; screen.show(buildScreenView()); updateBacklight(); }
    heapProbe(6);
    screen.loop();
    heapProbe(7);
    uint32_t t3b = millis(); if (t3b - t3 > loopStats.screen) loopStats.screen = t3b - t3;
  }
  uint32_t t3 = millis(); if (t3 - t2 > loopStats.web) loopStats.web = t3 - t2;
  handleSerialCommand();
  uint32_t now = millis();  // 必须在 poll 之后取，否则标签时间戳比 now 新，无符号相减会绕回

  const Config& c = store.config;

  // 执行网页发来的动作
  if (pendingCmd != PC_NONE) {
    int cmd = pendingCmd;
    pendingCmd = PC_NONE;
    switch (cmd) {
      case PC_CHECK:        startCheck(); break;
      case PC_ENROLL_START: startEnroll(); break;
      case PC_ENROLL_STOP:  stopEnroll(); break;
      case PC_CONFIG:       applyConfig(); break;
    }
    now = millis();
  }

  if (web.updating() && reader.streaming()) reader.stopInventory();   // 上传固件期间读写器不发射
  if (pendRestartFlags >= 0) {
    dbgMagic = 0x44424731; dbgFlagsRaw = (uint32_t)pendRestartFlags;
    nlog("按请求重启 dbg=%d", pendRestartFlags);
    delay(100);
    ESP.restart();
  }
  // 模块掉线重试
  if (!(dbgFlags & DBG_NO_READER) && !reader.ok() && now - lastReaderRetry > 30000) {
    lastReaderRetry = now;
    if (reader.handshake(800, 1)) reader.configure((uint8_t)c.power, c.readerBeep);
  }

  switch (mode) {
    case M_IDLE: {
      // 固件上传期间不发射：读写器每次盘存瞬间电流 1~2A，和 Wi-Fi 大流量、写闪存叠在一起
      // 会让 Wi-Fi 驱动随机崩溃（2026-11-24 coredump：task=wifi ppTask LoadProhibited），停掉盘存后上传就稳了
      bool netBusy = web.updating() || (weather.busy() && !(dbgFlags & DBG_NO_EXCL));   // 网络正忙：读写器先不发射
      if (!netBusy && !(dbgFlags & DBG_NO_READER) && now - lastPoll >= (uint32_t)c.pollIdleMs) {
        lastPoll = now;
        reader.requestInventoryOnce();
      }
      // 刚开机时钟还是 1970 年，算出的目标日是错的；给 NTP 最多 20 秒，之后（比如没连上外网）照常检查
      if (bagSeenSince(modeSince)) {
        if (!timeSynced && now - lastTimeProbe >= 500) { lastTimeProbe = now; nowDT(); }
        if (timeSynced || now >= 20000) startCheck();
      }
      break;
    }

    case M_CHECKING: {
      // 自适应窗口：最短 checkWindowMs 之后，每 pollCheckMs 比对一次，
      // 要求的东西全读到就立刻出结果；没读齐继续盘，到 checkMaxMs（默认 3 秒）就转结果，不再延长。
      // 结果态还会继续找（只升不降），所以早点出结果不会漏：晚读到的会补上。
      int32_t elapsed = (int32_t)(now - modeSince);
      bool tick = now - lastPoll >= (uint32_t)c.pollCheckMs;
      if (tick) {
        lastPoll = now;
        if (!reader.streaming()) reader.requestInventoryOnce();
      }
      if (elapsed >= c.checkWindowMs && (tick || elapsed >= c.checkMaxMs)) {
        runCheck((uint32_t)elapsed + 500);
        bool timeout = elapsed >= c.checkMaxMs;
        if (result.complete() || timeout) {
          Serial.printf("[check] 用时 %ld ms%s，盘存 %lu 帧 %lu 条标签\n", (long)elapsed,
                        result.complete() ? "，找齐" : "，超时判缺",
                        (unsigned long)(reader.tagFrames() - checkFrames0), (unsigned long)(reader.tagsTotal() - checkTags0));
          checkStartMs = modeSince;
          if (result.complete()) reader.stopInventory();
          showResult(true);
          setMode(M_RESULT);
        }
      }
      break;
    }

    case M_RESULT:
      // 结果态只盯书包在不在，不重新比对：书包一直放着就一直显示这次的结果。
      // 书包连续 idleTimeoutMs 没读到才算拿走 → 回待机；之后再读到书包才开始下一次检查。
      // 还缺东西：连续盘存保持开着，每 pollCheckMs 比对一次；已经齐了：停连续盘存，每 pollResultMs 盘一次只看书包
      {
        bool searching = haveResult && !result.complete();
        uint32_t interval = searching ? (uint32_t)c.pollCheckMs : (uint32_t)c.pollResultMs;
        if (now - lastPoll >= interval) {
          lastPoll = now;
          if (!reader.streaming()) reader.requestInventoryOnce();
          // 只升不降：还缺东西就继续找（取检查开始以来读到的并集），缺的后来读到了就改绿；
          // 已经齐了就不再比对，绿灯不会因为某轮没读到而变红。
          if (searching) {
            size_t missBefore = result.todo(), extraBefore = result.extra.size();
            runCheck(now - checkStartMs + 500);
            if (result.todo() < missBefore) {
              Serial.printf("[check] 补读到，还缺 %u 项\n", (unsigned)result.todo());
              if (result.complete()) reader.stopInventory();
              showResult(true);
            }
            if (result.todo() < missBefore || result.extra.size() != extraBefore) web.pushState();
          }
        }
      }
      // 结果是在时钟没对好时算的（开机即检查、没连外网）：时钟一对好就按正确的目标日重算一次
      if (!resultSynced && now - lastTimeProbe >= 1000) {
        lastTimeProbe = now;
        nowDT();
        if (timeSynced) {
          runCheck(now - checkStartMs + 500);
          Serial.printf("[check] 时钟已同步，按 %s 重算：缺 %u 件\n", result.target.label.c_str(), (unsigned)result.missing.size());
          if (result.complete()) reader.stopInventory(); else if (c.continuousCheck && reader.ok()) reader.startInventory();
          showResult(true);
          web.pushState();
        }
      }
      // 下不下雨的判断变了（预报晚到、整点刷新后变了、网页上改了雨具模式）：按新的重算一次，蓝灯随之亮灭
      if (haveResult && now - lastRainProbe >= 1000) {
        lastRainProbe = now;
        if (rainFor(result.target.date).expected != result.rainExpected) {
          runCheck(now - checkStartMs + 500);
          Serial.printf("[check] 天气判断变了，重算：%s\n", result.rainMissing ? "缺雨具" : result.rainExpected ? "有雨，雨具已带或未登记" : "不下雨");
          if (result.complete()) reader.stopInventory(); else if (c.continuousCheck && reader.ok()) reader.startInventory();
          showResult(true);
          web.pushState();
        }
      }
      {
        uint32_t ref = lastItemMillis();
        if (ref < modeSince) ref = modeSince;  // 从没读到过书包（串口手动检查）也至少保持 idleTimeoutMs
        if ((int32_t)(now - ref) >= c.idleTimeoutMs) setMode(M_IDLE);
      }
      break;

    case M_ENROLL:
      if (now - lastPoll >= (uint32_t)c.pollCheckMs) {
        lastPoll = now;
        reader.requestInventoryOnce();
        std::set<std::string> present = reader.present(c.enrollWindowMs);
        size_t before = enrollCandidates.size();
        for (const auto& epc : present)
          if (!store.findBook(epc) && (int32_t)(reader.lastSeenOf(epc) - enrollSince) >= 0) enrollCandidates.insert(epc);
        if (enrollCandidates.size() != before) web.pushState();
      }
      if ((int32_t)(now - enrollSince) >= c.enrollWindowMs) setMode(M_IDLE);
      break;
  }

  if (now - lastHeartbeat >= 5000) {
    lastHeartbeat = now;
    web.pushState();
  }
  heapProbe(9);
  { uint32_t t4 = millis(); if (t4 - now > loopStats.sm) loopStats.sm = t4 - now; lastLoopMs = t4; }
}
