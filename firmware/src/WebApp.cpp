#include "WebApp.h"
#include <WiFi.h>
#include <AsyncJson.h>
#include <LittleFS.h>
#include <Update.h>

void WebApp::sendJson(AsyncWebServerRequest* req, const JsonDocument& doc, int code) {
  AsyncResponseStream* res = req->beginResponseStream("application/json; charset=utf-8");
  res->setCode(code);
  serializeJson(doc, *res);
  req->send(res);
}

void WebApp::sendOk(AsyncWebServerRequest* req) {
  req->send(200, "application/json; charset=utf-8", "{\"ok\":true}");
}

void WebApp::sendError(AsyncWebServerRequest* req, const String& msg, int code) {
  JsonDocument doc;
  doc["error"] = msg;
  sendJson(req, doc, code);
}

void WebApp::buildState(String& out) {
  JsonDocument doc;
  JsonObject o = doc.to<JsonObject>();
  o["type"] = "state";
  if (hooks_.fillState) hooks_.fillState(o);
  serializeJson(doc, out);
}

void WebApp::pushState() {
  if (ws_.count() == 0) return;
  String s;
  buildState(s);
  ws_.textAll(s);
}

void WebApp::addPutHandler(const char* uri, std::function<bool(JsonVariantConst, String&)> apply,
                           std::function<void(JsonDocument&)> reply) {
  auto* h = new AsyncCallbackJsonWebHandler(uri, [this, apply, reply](AsyncWebServerRequest* req, JsonVariant& json) {
    String err;
    if (!apply(json, err)) { sendError(req, err.isEmpty() ? "保存失败" : err); return; }
    JsonDocument doc;
    reply(doc);
    sendJson(req, doc);
  });
  h->setMethod(HTTP_PUT);
  h->setMaxContentLength(16 * 1024);
  server_.addHandler(h);
}

void WebApp::begin(Store& store, const Hooks& hooks) {
  store_ = &store;
  hooks_ = hooks;

  // ---- 静态页面（只放出 index.html，避免暴露 config.json）----
  auto servePage = [](AsyncWebServerRequest* req) {
    if (LittleFS.exists("/index.html")) {
      AsyncWebServerResponse* res = req->beginResponse(LittleFS, "/index.html", "text/html; charset=utf-8");
      res->addHeader("Cache-Control", "no-cache");   // 页面更新后手机不用清缓存
      req->send(res);
    }
    else req->send(200, "text/plain; charset=utf-8", "index.html 未上传，请执行 pio run -t uploadfs");
  };
  server_.on("/", HTTP_GET, servePage);
  server_.on("/index.html", HTTP_GET, servePage);

  // ---- WebSocket ----
  ws_.onEvent([this](AsyncWebSocket*, AsyncWebSocketClient* client, AwsEventType type, void*, uint8_t*, size_t) {
    if (type == WS_EVT_CONNECT) {
      String s;
      buildState(s);
      client->text(s);
    }
  });
  server_.addHandler(&ws_);

  // ---- GET ----
  server_.on("/api/state", HTTP_GET, [this](AsyncWebServerRequest* req) {
    JsonDocument doc;
    JsonObject o = doc.to<JsonObject>();
    if (hooks_.fillState) hooks_.fillState(o);
    sendJson(req, doc);
  });
  server_.on("/api/books", HTTP_GET, [this](AsyncWebServerRequest* req) {
    JsonDocument doc;
    store_->booksToJson(doc.to<JsonArray>());
    sendJson(req, doc);
  });
  server_.on("/api/timetable", HTTP_GET, [this](AsyncWebServerRequest* req) {
    JsonDocument doc;
    store_->timetableToJson(doc.to<JsonObject>());
    sendJson(req, doc);
  });
  server_.on("/api/overrides", HTTP_GET, [this](AsyncWebServerRequest* req) {
    JsonDocument doc;
    store_->overridesToJson(doc.to<JsonObject>());
    sendJson(req, doc);
  });
  server_.on("/api/config", HTTP_GET, [this](AsyncWebServerRequest* req) {
    JsonDocument doc;
    store_->configToJson(doc.to<JsonObject>(), false);
    sendJson(req, doc);
  });

  // ---- PUT ----
  addPutHandler("/api/books",
    [this](JsonVariantConst j, String& err) {
      if (!j.is<JsonArrayConst>()) { err = "需要数组"; return false; }
      if (!store_->booksFromJson(j.as<JsonArrayConst>(), err)) return false;
      if (!store_->saveBooks()) { err = "写入 books.json 失败"; return false; }
      return true;
    },
    [this](JsonDocument& d) { store_->booksToJson(d.to<JsonArray>()); });

  addPutHandler("/api/timetable",
    [this](JsonVariantConst j, String& err) {
      if (!j.is<JsonObjectConst>()) { err = "需要对象"; return false; }
      if (!store_->timetableFromJson(j.as<JsonObjectConst>(), err)) return false;
      if (!store_->saveTimetable()) { err = "写入 timetable.json 失败"; return false; }
      return true;
    },
    [this](JsonDocument& d) { store_->timetableToJson(d.to<JsonObject>()); });

  addPutHandler("/api/overrides",
    [this](JsonVariantConst j, String& err) {
      if (!j.is<JsonObjectConst>()) { err = "需要对象"; return false; }
      if (!store_->overridesFromJson(j.as<JsonObjectConst>(), err)) return false;
      if (!store_->saveOverrides()) { err = "写入 overrides.json 失败"; return false; }
      return true;
    },
    [this](JsonDocument& d) { store_->overridesToJson(d.to<JsonObject>()); });

  addPutHandler("/api/config",
    [this](JsonVariantConst j, String& err) {
      if (!j.is<JsonObjectConst>()) { err = "需要对象"; return false; }
      if (!store_->configFromJson(j.as<JsonObjectConst>(), err)) return false;
      if (!store_->saveConfig()) { err = "写入 config.json 失败"; return false; }
      if (hooks_.onConfigChanged) hooks_.onConfigChanged();
      return true;
    },
    [this](JsonDocument& d) { store_->configToJson(d.to<JsonObject>(), false); });

  // ---- POST 动作 ----
  server_.on("/api/check", HTTP_POST, [this](AsyncWebServerRequest* req) {
    if (hooks_.onCheck) hooks_.onCheck();
    sendOk(req);
  });
  server_.on("/api/enroll/start", HTTP_POST, [this](AsyncWebServerRequest* req) {
    if (hooks_.onEnrollStart) hooks_.onEnrollStart();
    sendOk(req);
  });
  server_.on("/api/enroll/stop", HTTP_POST, [this](AsyncWebServerRequest* req) {
    if (hooks_.onEnrollStop) hooks_.onEnrollStop();
    sendOk(req);
  });

  // ---- OTA：POST /api/update，multipart 里带 firmware.bin（字段名随意）----
  // 数据到一块写一块（Update 库写到当前没在跑的那个 app 分区），上传结束后回 JSON，
  // 再过 0.8 秒重启，这样回复能先发出去。失败时分区不会被切换，重启后仍是旧固件。
  server_.on("/api/update", HTTP_POST,
    [this](AsyncWebServerRequest* req) {
      JsonDocument doc;
      if (updateDone_) {
        doc["ok"] = true;
        doc["bytes"] = updateBytes_;
        doc["restart"] = true;
        sendJson(req, doc);
        updateDone_ = false;
        rebootAt_ = millis() + 800;
        Serial.printf("[ota] 写入 %u 字节成功，0.8 秒后重启\n", (unsigned)updateBytes_);
      } else {
        doc["ok"] = false;
        doc["error"] = updateErr_.isEmpty() ? "没有收到固件文件" : updateErr_;
        sendJson(req, doc, 400);
      }
    },
    [this](AsyncWebServerRequest* req, String, size_t index, uint8_t* data, size_t len, bool final) {
      // 连接中途断开（Wi-Fi 信号差、客户端取消）时不会再有"最后一块"，要自己收尾，否则 updating_ 一直是 true，
      // 主循环会一直以为在升级而不让读写器轮询（书包放上去没反应，要重启才好）。
      if (index == 0) req->onDisconnect([this]() { if (updating_) abortUpdate("连接中途断开"); });
      handleUpdateChunk(index, data, len, final);
    });

  // ---- 网页更新：POST /api/page，multipart 上传 index.html ----
  // 先写到 /index.html.new，收完再改名覆盖，中途断了不会留下半个页面；books/timetable 等 JSON 不动，
  // 这样改网页不用 uploadfs（uploadfs 会清掉登记的数据）。
  server_.on("/api/page", HTTP_POST,
    [this](AsyncWebServerRequest* req) {
      JsonDocument doc;
      if (pageDone_) {
        doc["ok"] = true;
        doc["bytes"] = pageBytes_;
        sendJson(req, doc);
        pageDone_ = false;
      } else {
        doc["ok"] = false;
        doc["error"] = pageErr_.isEmpty() ? "没有收到文件" : pageErr_;
        sendJson(req, doc, 400);
      }
    },
    [this](AsyncWebServerRequest*, String, size_t index, uint8_t* data, size_t len, bool final) {
      handlePageChunk(index, data, len, final);
    });

  server_.onNotFound([this](AsyncWebServerRequest* req) {
    if (req->method() == HTTP_OPTIONS) { req->send(204); return; }
    if (captive_ && req->method() == HTTP_GET && !req->url().startsWith("/api/")) {
      // 手机连上热点后会探测 /generate_204、/hotspot-detect.html 之类的地址，重定向到首页就会弹出设置页
      req->redirect(String("http://") + WiFi.softAPIP().toString() + "/");
      return;
    }
    sendError(req, "not found", 404);
  });
}

void WebApp::start() {
  server_.begin();
  Serial.println("[web] server started on :80");
}

void WebApp::handleUpdateChunk(size_t index, uint8_t* data, size_t len, bool final) {
  if (index == 0) {
    updateErr_ = "";
    updateDone_ = false;
    updateBytes_ = 0;
    if (Update.isRunning()) Update.abort();   // 上一次上传中途断了
    // 先看文件头：ESP32 固件镜像第 1 字节 0xE9，第 12~13 字节是芯片型号
    if (len < 16 || data[0] != 0xE9) { updateErr_ = "不是 ESP32 固件文件（请选 .pio/build/esp32s3/firmware.bin）"; return; }
#ifdef CONFIG_IDF_FIRMWARE_CHIP_ID
    uint16_t chip = (uint16_t)data[12] | ((uint16_t)data[13] << 8);
    if (chip != CONFIG_IDF_FIRMWARE_CHIP_ID) {
      updateErr_ = String("固件芯片型号不符（文件 0x") + String(chip, HEX) + "，板子 0x" + String(CONFIG_IDF_FIRMWARE_CHIP_ID, HEX) + "）";
      return;
    }
#endif
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      updateErr_ = String("无法开始升级：") + Update.errorString();
      return;
    }
    updating_ = true;
    Serial.println("[ota] 开始接收固件");
  }
  lastChunkMs_ = millis();
  if (!updateErr_.isEmpty()) return;      // 已出错，剩下的数据直接丢
  if (len && Update.write(data, len) != len) {
    updateErr_ = String("写入失败：") + Update.errorString();
    Update.abort();
    updating_ = false;
    return;
  }
  updateBytes_ += len;
  if (final) {
    updating_ = false;
    if (Update.end(true)) updateDone_ = true;
    else updateErr_ = String("校验失败：") + Update.errorString();
  }
}

void WebApp::handlePageChunk(size_t index, uint8_t* data, size_t len, bool final) {
  static const char* kTmp = "/index.html.new";
  if (index == 0) {
    pageErr_ = "";
    pageDone_ = false;
    pageBytes_ = 0;
    if (pageFile_) pageFile_.close();
    if (len < 9 || strncasecmp((const char*)data, "<!doctype", 9) != 0) { pageErr_ = "不是网页文件（应以 <!DOCTYPE 开头）"; return; }
    pageFile_ = LittleFS.open(kTmp, "w");
    if (!pageFile_) { pageErr_ = "LittleFS 打不开临时文件"; return; }
  }
  if (!pageErr_.isEmpty()) return;
  if (len && pageFile_.write(data, len) != len) {
    pageErr_ = "写入 LittleFS 失败（空间不够？）";
    pageFile_.close();
    LittleFS.remove(kTmp);
    return;
  }
  pageBytes_ += len;
  if (final) {
    pageFile_.close();
    LittleFS.remove("/index.html");
    if (LittleFS.rename(kTmp, "/index.html")) { pageDone_ = true; Serial.printf("[web] index.html 已更新，%u 字节\n", (unsigned)pageBytes_); }
    else pageErr_ = "改名失败";
  }
}

void WebApp::abortUpdate(const char* why) {
  updateErr_ = String("上传中断：") + why;   // 先置错误：万一还有迟到的数据块，handleUpdateChunk 会直接丢掉
  updating_ = false;
  updateDone_ = false;
  if (Update.isRunning()) Update.abort();
  Serial.printf("[ota] %s，已放弃这次升级，继续跑当前固件\n", updateErr_.c_str());
}

void WebApp::loop() {
  uint32_t now = millis();
  // 兜底：连接挂死（没断开也没数据）超过 15 秒，同样放弃
  // 用有符号差：lastChunkMs_ 是网络任务写的，可能比这里的 now 还新，无符号相减会绕成一个巨大的数而误判
  if (updating_ && (int32_t)(now - lastChunkMs_) > 15000) abortUpdate("15 秒没有收到数据");
  if (now - lastCleanup_ > 1000) {
    lastCleanup_ = now;
    ws_.cleanupClients();
  }
  if (rebootAt_ && (int32_t)(now - rebootAt_) >= 0) {
    Serial.println("[ota] restart");
    delay(50);
    ESP.restart();
  }
}
