// Store — LittleFS 上的 JSON 持久化：books / timetable / overrides / config
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <vector>
#include "BagCheck.h"

struct WifiNet { String ssid; String pass; };

struct Config {
  // 记住的 Wi-Fi（最多 MAX_WIFI 个，最近连成功的排最前）。旧配置里的 wifiSsid/wifiPass 读进来算第一个。
  static const int MAX_WIFI = 3;
  std::vector<WifiNet> wifiNets;
  void rememberWifi(const String& ssid, const String& pass);   // 放到最前，超出 MAX_WIFI 丢掉最旧的
  bool forgetWifi(const String& ssid);
  const WifiNet* findWifi(const String& ssid) const;
  String hostname = "shubao";      // mDNS: http://shubao.local
  String tz = "CST-8";             // 北京时间
  String ntp = "ntp.aliyun.com";
  int cutoffHour = 18;             // 几点以后看"明天"的课
  int power = 20;                  // 读写器功率 dBm（0~30）
  int pollIdleMs = 1000;           // 待机轮询间隔（每秒看一次书包来了没有）
  int pollCheckMs = 300;           // 检查中轮询间隔
  int checkWindowMs = 1000;        // 检查最短时长：到了之后只要找齐就立刻出结果
  int checkMaxMs = 3000;           // 检查最长时长：没找齐到这个时间就转结果（结果态还会继续找，读到了就补上）
  bool continuousCheck = true;     // 检查期间用模块的连续盘存(0x21)，false 则每 pollCheckMs 发一次 0x22
  int pollResultMs = 1000;         // 结果态轮询间隔
  int presentWindowMs = 3000;      // 结果态：多久没读到算离开
  int idleTimeoutMs = 5000;        // 结果态：多久没任何标签回到待机
  int enrollWindowMs = 8000;       // 登记窗口
  int ledBrightness = 60;          // 0~255
  bool readerBeep = false;         // 读写模块自带蜂鸣器（协议工作参数里的 beep）
  // 雨具检查：目标日白天（6~18 点）最大降水概率 ≥ rainProb 算下雨天，要至少带一件雨具
  String rainMode = "auto";        // auto 按天气预报 / on 一律当下雨（演示、预报不准时）/ off 不检查雨具
  int rainProb = 50;               // 降水概率阈值 %
  double lat = 31.23;              // 天气预报用的位置（默认上海静安）
  double lon = 121.45;
  // 圆屏（GC9A01）
  int screenRotation = 0;          // 0~3，屏幕装在盒子上的朝向
  int screenBrightness = 80;       // 1~100 背光
  int screenNightFrom = 22;        // 夜间熄屏时段（待机时）：from 点到 to 点；两者相等 = 不熄屏
  int screenNightTo = 6;
};

class Store {
 public:
  static constexpr const char* BOOKS_PATH     = "/books.json";
  static constexpr const char* TIMETABLE_PATH = "/timetable.json";
  static constexpr const char* OVERRIDES_PATH = "/overrides.json";
  static constexpr const char* CONFIG_PATH    = "/config.json";

  std::vector<bag::Book> books;
  bag::Timetable         timetable;
  bag::Overrides         overrides;
  Config                 config;

  bool begin();     // 挂载 LittleFS 并加载全部文件（缺失则用默认值）

  bool saveBooks();
  bool saveTimetable();
  bool saveOverrides();
  bool saveConfig();

  // JSON <-> 结构体（WebApp 复用）；From* 失败时填 err 且不修改成员
  void booksToJson(JsonArray arr) const;
  bool booksFromJson(JsonArrayConst arr, String& err);
  void timetableToJson(JsonObject o) const;
  bool timetableFromJson(JsonObjectConst o, String& err);
  void overridesToJson(JsonObject o) const;
  bool overridesFromJson(JsonObjectConst o, String& err);
  void configToJson(JsonObject o, bool includeSecrets = false) const;
  bool configFromJson(JsonObjectConst o, String& err);   // 只更新出现的字段

  const bag::Book* findBook(const std::string& epc) const;
  static bool isValidEpc(const String& epc);

 private:
  void loadBooks();
  void loadTimetable();
  void loadOverrides();
  void loadConfig();
  bool readJson(const char* path, JsonDocument& doc);
  bool writeJson(const char* path, const JsonDocument& doc);
};
