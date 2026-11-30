// WebApp — HTTP REST + WebSocket（ESPAsyncWebServer）
// 接口约定见 README：/api/state /api/books /api/timetable /api/overrides /api/config
//                    POST /api/check /api/enroll/start /api/enroll/stop
//                    POST /api/update（multipart 上传 firmware.bin，写入另一个 app 分区后重启）
//                    POST /api/page（multipart 上传 index.html 写进 LittleFS，不动 JSON 数据）
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <LittleFS.h>
#include <functional>
#include "Store.h"

class WebApp {
 public:
  struct Hooks {
    std::function<void(JsonObject)> fillState;       // 填充 /api/state 的内容
    std::function<void()>           onCheck;         // 立即检查
    std::function<void()>           onEnrollStart;
    std::function<void()>           onEnrollStop;
    std::function<void()>           onConfigChanged; // 功率/亮度等需要立即生效
  };

  // begin() 只注册接口；start() 才真正开始监听。main.cpp 自己要加的接口必须夹在两者之间注册：
  // 服务器的路由表没有加锁，开始监听以后再往里加，会和正在处理请求的网络任务抢着改，把内存写坏（随机崩溃）。
  void begin(Store& store, const Hooks& hooks);
  void start();
  void loop();
  void pushState();                 // 推给所有 WebSocket 客户端
  size_t clients() { return ws_.count(); }
  bool updating() const { return updating_; }   // OTA 写入中（主循环可据此少干活）
  AsyncWebServer& server() { return server_; }  // main.cpp 自己加路由（/api/screen.bmp、/api/wifi…）
  void setCaptive(bool on) { captive_ = on; }   // 热点模式：没匹配到的地址都重定向到首页，手机会自动弹出设置页

 private:
  void buildState(String& out);
  void sendJson(AsyncWebServerRequest* req, const JsonDocument& doc, int code = 200);
  void sendOk(AsyncWebServerRequest* req);
  void sendError(AsyncWebServerRequest* req, const String& msg, int code = 400);
  void addPutHandler(const char* uri, std::function<bool(JsonVariantConst, String&)> apply,
                     std::function<void(JsonDocument&)> reply);

  AsyncWebServer  server_{80};
  AsyncWebSocket  ws_{"/ws"};
  Store*          store_ = nullptr;
  Hooks           hooks_;
  uint32_t        lastCleanup_ = 0;
  volatile bool   captive_ = false;

  // OTA
  void handleUpdateChunk(size_t index, uint8_t* data, size_t len, bool final);
  volatile bool   updating_   = false;
  volatile uint32_t lastChunkMs_ = 0;    // 最近一次收到固件数据的时刻；updating_ 期间太久没数据就算上传断了
  void abortUpdate(const char* why);     // 上传中途断开：丢掉写了一半的固件，清掉"正在升级"
  bool            updateDone_ = false;   // Update.end() 成功，等 POST 结束后回复并重启
  size_t          updateBytes_ = 0;
  String          updateErr_;
  uint32_t        rebootAt_   = 0;       // 非 0：到这个时刻 ESP.restart()

  // 网页更新
  void handlePageChunk(size_t index, uint8_t* data, size_t len, bool final);
  File            pageFile_;
  bool            pageDone_  = false;
  size_t          pageBytes_ = 0;
  String          pageErr_;
};
