#include "Weather.h"
#include <HTTPClient.h>
#include <WiFi.h>
#include <ArduinoJson.h>

// 诊断：堆完整性探针（main.cpp 里实现），第一次发现堆被写坏时记下探针编号
extern void heapProbe(int id);

static const uint32_t REFRESH_MS = 60UL * 60 * 1000;   // 成功后每小时刷新
static const uint32_t RETRY_MS   = 2UL * 60 * 1000;    // 连着失败好几次以后：2 分钟重试一次
static const uint32_t FAST_RETRY_MS = 10UL * 1000;     // 刚失败：10 秒后重试
static const int DAY_FROM = 6, DAY_TO = 18;            // 只看上学放学的时段，半夜下雨不算

void Weather::begin() {
  if (!mu_) mu_ = xSemaphoreCreateMutex();
}

void Weather::loop(bool online, double lat, double lon) {
  online_ = online;
  if (!online || working_) return;
  uint32_t now = millis();
  if (!force_ && nextAt_ != 0 && (int32_t)(now - nextAt_) < 0) return;
  force_ = false;
  lat_ = lat; lon_ = lon;
  busy_ = true;
  working_ = true;
  nextAt_ = now + RETRY_MS;   // 任务结束时会按成功/失败改成 REFRESH_MS / FAST_RETRY_MS
  if (nextAt_ == 0) nextAt_ = 1;
  if (inline_) { fetch(); return; }
  BaseType_t okTask = core_ < 0 ? xTaskCreate(taskEntry, "weather", stack_, this, 1, nullptr)
                                : xTaskCreatePinnedToCore(taskEntry, "weather", stack_, this, 1, nullptr, core_);
  if (okTask != pdPASS) {
    busy_ = false;
    working_ = false;
    Serial.println("[weather] 创建任务失败");
  }
}

void Weather::taskEntry(void* arg) {
  static_cast<Weather*>(arg)->fetch();
  vTaskDelete(nullptr);
}

void Weather::fetch() {
  char url[256];
  snprintf(url, sizeof(url),
           "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
           "&hourly=precipitation_probability,precipitation&daily=temperature_2m_max,temperature_2m_min"
           "&timezone=auto&forecast_days=%d",
           lat_, lon_, DAYS);
  String err;
  Day days[DAYS];
  int count = 0;
  heapProbe(20);
  if (testFail_) {
    delay(2000);
    err = "测试：模拟超时";
  } else {
    HTTPClient http;
    http.setConnectTimeout(8000);
    http.setTimeout(8000);
    if (!http.begin(url)) {
      err = "URL 无效";
    } else {
      int code = http.GET();
      heapProbe(21);
      if (code != 200) {
        err = code > 0 ? String("HTTP ") + code : String("连不上天气服务：") + http.errorToString(code);
      } else {
        String body = http.getString();
        heapProbe(22);
        JsonDocument doc;
        DeserializationError de = deserializeJson(doc, body);
        heapProbe(23);
        JsonArrayConst t = doc["hourly"]["time"];
        JsonArrayConst p = doc["hourly"]["precipitation_probability"];
        JsonArrayConst m = doc["hourly"]["precipitation"];
        if (de || t.isNull() || t.size() == 0) {
          err = de ? String("解析失败：") + de.c_str() : String("回应里没有 hourly.time");
        } else {
          for (size_t i = 0; i < t.size(); ++i) {
            const char* ts = t[i] | "";            // "2026-11-08T07:00"
            if (strlen(ts) < 13) continue;
            int hour = (ts[11] - '0') * 10 + (ts[12] - '0');
            if (count == 0 || strncmp(days[count - 1].date, ts, 10) != 0) {
              if (count >= DAYS) break;
              memcpy(days[count].date, ts, 10); days[count].date[10] = 0;
              ++count;
            }
            if (hour < DAY_FROM || hour > DAY_TO) continue;
            Day& d = days[count - 1];
            if (i < p.size() && !p[i].isNull()) { int v = p[i].as<int>(); if (v > d.prob) d.prob = v; }
            if (i < m.size() && !m[i].isNull()) d.mm += m[i].as<float>();
          }
          if (count == 0) err = "回应里没有可用的日期";
          // 每日最高/最低温，按日期对上
          JsonArrayConst dt = doc["daily"]["time"];
          JsonArrayConst tx = doc["daily"]["temperature_2m_max"];
          JsonArrayConst tn = doc["daily"]["temperature_2m_min"];
          for (size_t i = 0; i < dt.size(); ++i) {
            const char* ds = dt[i] | "";
            for (int k = 0; k < count; ++k) {
              if (strncmp(days[k].date, ds, 10) != 0) continue;
              if (i < tx.size() && !tx[i].isNull()) days[k].tmax = tx[i].as<float>();
              if (i < tn.size() && !tn[i].isNull()) days[k].tmin = tn[i].as<float>();
            }
          }
        }
      }
      heapProbe(24);
      http.end();
    }
  }
  heapProbe(25);
  xSemaphoreTake(mu_, portMAX_DELAY);
  if (err.isEmpty()) {
    for (int i = 0; i < count; ++i) days_[i] = days[i];
    count_ = count;
    err_ = "";
  } else {
    err_ = err;   // 保留上一次取到的数据，日期对得上就还能用
  }
  xSemaphoreGive(mu_);
  if (err.isEmpty()) {
    uint32_t now = millis();
    lastOkMs_ = now ? now : 1;
    failCount_ = 0;
    nextAt_ = now + REFRESH_MS; if (nextAt_ == 0) nextAt_ = 1;
    xSemaphoreTake(mu_, portMAX_DELAY); diag_ = ""; xSemaphoreGive(mu_);
    Serial.printf("[weather] 取到 %d 天：", count);
    for (int i = 0; i < count; ++i) Serial.printf("%s %d%% %.1fmm %.0f~%.0f℃  ", days[i].date + 5, days[i].prob, days[i].mm, days[i].tmin, days[i].tmax);
    Serial.println();
  } else {
    Serial.printf("[weather] 失败：%s\n", err.c_str());
    ++failCount_;
    busy_ = false;   // HTTP 已经结束，读写器可以恢复轮询；下面查网络只是几个很小的连接
    String d = checkNet();
    xSemaphoreTake(mu_, portMAX_DELAY); diag_ = d; xSemaphoreGive(mu_);
    Serial.printf("[weather] 网络检查：%s\n", d.c_str());
    // 查完网络再开始计时：刚失败 10 秒后重试，连着失败 FAST_RETRIES 次以后放慢到 2 分钟一次
    uint32_t now = millis();
    nextAt_ = now + (failCount_ <= FAST_RETRIES ? FAST_RETRY_MS : RETRY_MS); if (nextAt_ == 0) nextAt_ = 1;
  }
  heapProbe(26);
  if (!inline_) stackFreeMin_ = uxTaskGetStackHighWaterMark(nullptr);
  busy_ = false;
  ++eventSeq_;
  working_ = false;
}

// 天气取不到时，从近到远查一遍是哪一段不通：Wi-Fi → 外网 → 域名解析 → 天气服务器
String Weather::checkNet() {
  if (WiFi.status() != WL_CONNECTED) return "Wi-Fi 没连上";
  auto tcp = [](IPAddress ip, uint16_t port, int32_t ms) {
    WiFiClient c;
    bool ok = c.connect(ip, port, ms);
    c.stop();
    return ok;
  };
  // 外网：连两个公共 DNS 的 53 端口，直接用 IP，不依赖域名解析
  if (!tcp(IPAddress(223, 5, 5, 5), 53, 3000) && !tcp(IPAddress(119, 29, 29, 29), 53, 3000))
    return "Wi-Fi 连着，但外网不通";
  IPAddress ip;
  if (!WiFi.hostByName("api.open-meteo.com", ip)) return "外网通，但域名解析失败";
  if (!tcp(ip, 80, 4000)) return "外网通，但连不上天气服务器";
  return "网络正常，天气服务器响应慢";
}

bool Weather::fetching() {
  if (hasData() || !online_) return false;
  return working_ || failCount_ <= FAST_RETRIES;
}

String Weather::netDiag() {
  if (!mu_) return "";
  xSemaphoreTake(mu_, portMAX_DELAY);
  String d = diag_;
  xSemaphoreGive(mu_);
  return d;
}

int Weather::retryInSec() const {
  if (working_ || nextAt_ == 0) return -1;
  int32_t left = (int32_t)(nextAt_ - millis());
  return left > 0 ? (int)((left + 999) / 1000) : 0;
}

bool Weather::lookup(const std::string& date, Day& out) {
  if (!mu_) return false;
  bool found = false;
  xSemaphoreTake(mu_, portMAX_DELAY);
  for (int i = 0; i < count_; ++i) if (date == days_[i].date) { out = days_[i]; found = true; break; }
  xSemaphoreGive(mu_);
  return found;
}

bool Weather::hasData() {
  if (!mu_) return false;
  xSemaphoreTake(mu_, portMAX_DELAY);
  bool has = count_ > 0;
  xSemaphoreGive(mu_);
  return has;
}

String Weather::lastError() {
  if (!mu_) return "";
  xSemaphoreTake(mu_, portMAX_DELAY);
  String e = err_;
  xSemaphoreGive(mu_);
  return e;
}
