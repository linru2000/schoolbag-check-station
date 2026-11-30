#include "Store.h"
#include <LittleFS.h>

static const char* kDefaultSubjects[] = {"语文", "数学", "英语", "科学", "道法", "体育", "美术", "音乐"};
static const char* kDayKeys[] = {"mon", "tue", "wed", "thu", "fri", "sat", "sun"};

bool Store::begin() {
  if (!LittleFS.begin(true)) {
    Serial.println("[store] LittleFS mount failed");
    return false;
  }
  loadConfig();
  loadBooks();
  loadTimetable();
  loadOverrides();
  Serial.printf("[store] loaded: %u books, %u subjects, %u overrides\n",
                (unsigned)books.size(), (unsigned)timetable.subjects.size(), (unsigned)overrides.size());
  return true;
}

bool Store::readJson(const char* path, JsonDocument& doc) {
  File f = LittleFS.open(path, "r");
  if (!f) return false;
  DeserializationError e = deserializeJson(doc, f);
  f.close();
  if (e) {
    Serial.printf("[store] %s parse error: %s\n", path, e.c_str());
    return false;
  }
  return true;
}

bool Store::writeJson(const char* path, const JsonDocument& doc) {
  String tmp = String(path) + ".tmp";
  File f = LittleFS.open(tmp, "w");
  if (!f) {
    Serial.printf("[store] open %s for write failed\n", tmp.c_str());
    return false;
  }
  size_t n = serializeJson(doc, f);
  f.close();
  if (n == 0) return false;
  LittleFS.remove(path);
  return LittleFS.rename(tmp, path);
}

bool Store::isValidEpc(const String& epc) {
  if (epc.length() < 4 || epc.length() > 64 || (epc.length() % 2) != 0) return false;
  for (size_t i = 0; i < epc.length(); ++i) {
    char c = epc[i];
    if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
  }
  return true;
}

const bag::Book* Store::findBook(const std::string& epc) const {
  for (const auto& b : books) if (b.epc == epc) return &b;
  return nullptr;
}

// ---------- books ----------
void Store::booksToJson(JsonArray arr) const {
  for (const auto& b : books) {
    JsonObject o = arr.add<JsonObject>();
    o["epc"] = b.epc;
    o["name"] = b.name;
    o["subject"] = b.subject;
    o["kind"] = b.kind;
  }
}

bool Store::booksFromJson(JsonArrayConst arr, String& err) {
  std::vector<bag::Book> out;
  for (JsonObjectConst o : arr) {
    String epc = o["epc"] | "";
    epc.toUpperCase();
    String name = o["name"] | "";
    String subject = o["subject"] | "";
    String kind = o["kind"] | "book";
    if (!isValidEpc(epc)) { err = "EPC 不合法: " + epc; return false; }
    if (name.isEmpty()) { err = "名称不能为空 (" + epc + ")"; return false; }
    if (!bag::isValidKind(kind.c_str())) { err = "kind 只能是 book/daily/bag: " + kind; return false; }
    for (const auto& b : out) if (b.epc == epc.c_str()) { err = "EPC 重复: " + epc; return false; }
    out.push_back({epc.c_str(), name.c_str(), subject.c_str(), kind.c_str()});
  }
  books.swap(out);
  return true;
}

void Store::loadBooks() {
  books.clear();
  JsonDocument doc;
  if (!readJson(BOOKS_PATH, doc)) return;
  String err;
  if (!booksFromJson(doc.as<JsonArrayConst>(), err)) Serial.printf("[store] books.json: %s\n", err.c_str());
}

bool Store::saveBooks() {
  JsonDocument doc;
  booksToJson(doc.to<JsonArray>());
  return writeJson(BOOKS_PATH, doc);
}

// ---------- timetable ----------
void Store::timetableToJson(JsonObject o) const {
  JsonArray subj = o["subjects"].to<JsonArray>();
  for (const auto& s : timetable.subjects) subj.add(s);
  JsonObject days = o["days"].to<JsonObject>();
  for (const char* k : kDayKeys) {
    JsonArray a = days[k].to<JsonArray>();
    auto it = timetable.days.find(k);
    if (it != timetable.days.end()) for (const auto& s : it->second) a.add(s);
  }
}

bool Store::timetableFromJson(JsonObjectConst o, String& err) {
  bag::Timetable tt;
  JsonArrayConst subj = o["subjects"].as<JsonArrayConst>();
  for (JsonVariantConst v : subj) {
    const char* s = v.as<const char*>();
    if (s && *s) tt.subjects.push_back(s);
  }
  JsonObjectConst days = o["days"].as<JsonObjectConst>();
  for (JsonPairConst kv : days) {
    if (bag::weekdayIndex(kv.key().c_str()) < 0) { err = String("未知星期: ") + kv.key().c_str(); return false; }
    std::vector<std::string> list;
    for (JsonVariantConst v : kv.value().as<JsonArrayConst>()) {
      const char* s = v.as<const char*>();
      if (s && *s) list.push_back(s);
    }
    tt.days[kv.key().c_str()] = list;
  }
  if (tt.subjects.empty()) { err = "科目列表不能为空"; return false; }
  timetable = tt;
  return true;
}

void Store::loadTimetable() {
  timetable = bag::Timetable();
  JsonDocument doc;
  String err;
  if (readJson(TIMETABLE_PATH, doc) && timetableFromJson(doc.as<JsonObjectConst>(), err)) return;
  if (!err.isEmpty()) Serial.printf("[store] timetable.json: %s\n", err.c_str());
  for (const char* s : kDefaultSubjects) timetable.subjects.push_back(s);
}

bool Store::saveTimetable() {
  JsonDocument doc;
  timetableToJson(doc.to<JsonObject>());
  return writeJson(TIMETABLE_PATH, doc);
}

// ---------- overrides ----------
void Store::overridesToJson(JsonObject o) const {
  for (const auto& kv : overrides) {
    JsonObject d = o[kv.first].to<JsonObject>();
    JsonArray add = d["addBooks"].to<JsonArray>();
    for (const auto& e : kv.second.addBooks) add.add(e);
    JsonArray rm = d["removeSubjects"].to<JsonArray>();
    for (const auto& s : kv.second.removeSubjects) rm.add(s);
  }
}

bool Store::overridesFromJson(JsonObjectConst o, String& err) {
  bag::Overrides out;
  for (JsonPairConst kv : o) {
    String date = kv.key().c_str();
    if (date.length() != 10 || date[4] != '-' || date[7] != '-') { err = "日期格式应为 YYYY-MM-DD: " + date; return false; }
    bag::Override ov;
    JsonObjectConst d = kv.value().as<JsonObjectConst>();
    for (JsonVariantConst v : d["addBooks"].as<JsonArrayConst>()) {
      String epc = v.as<const char*>() ? v.as<const char*>() : "";
      epc.toUpperCase();
      if (!isValidEpc(epc)) { err = "EPC 不合法: " + epc; return false; }
      ov.addBooks.push_back(epc.c_str());
    }
    for (JsonVariantConst v : d["removeSubjects"].as<JsonArrayConst>()) {
      const char* s = v.as<const char*>();
      if (s && *s) ov.removeSubjects.push_back(s);
    }
    if (!ov.addBooks.empty() || !ov.removeSubjects.empty()) out[date.c_str()] = ov;
  }
  overrides.swap(out);
  return true;
}

void Store::loadOverrides() {
  overrides.clear();
  JsonDocument doc;
  if (!readJson(OVERRIDES_PATH, doc)) return;
  String err;
  if (!overridesFromJson(doc.as<JsonObjectConst>(), err)) Serial.printf("[store] overrides.json: %s\n", err.c_str());
}

bool Store::saveOverrides() {
  JsonDocument doc;
  overridesToJson(doc.to<JsonObject>());
  return writeJson(OVERRIDES_PATH, doc);
}

// ---------- config ----------
void Config::rememberWifi(const String& ssid, const String& pass) {
  forgetWifi(ssid);
  wifiNets.insert(wifiNets.begin(), WifiNet{ssid, pass});
  while ((int)wifiNets.size() > MAX_WIFI) wifiNets.pop_back();
}
bool Config::forgetWifi(const String& ssid) {
  for (size_t i = 0; i < wifiNets.size(); ++i)
    if (wifiNets[i].ssid == ssid) { wifiNets.erase(wifiNets.begin() + i); return true; }
  return false;
}
const WifiNet* Config::findWifi(const String& ssid) const {
  for (const auto& n : wifiNets) if (n.ssid == ssid) return &n;
  return nullptr;
}

void Store::configToJson(JsonObject o, bool includeSecrets) const {
  o["hostname"] = config.hostname;
  o["tz"] = config.tz;
  o["ntp"] = config.ntp;
  o["cutoffHour"] = config.cutoffHour;
  o["power"] = config.power;
  o["pollIdleMs"] = config.pollIdleMs;
  o["pollCheckMs"] = config.pollCheckMs;
  o["checkWindowMs"] = config.checkWindowMs;
  o["checkMaxMs"] = config.checkMaxMs;
  o["continuousCheck"] = config.continuousCheck;
  o["pollResultMs"] = config.pollResultMs;
  o["presentWindowMs"] = config.presentWindowMs;
  o["idleTimeoutMs"] = config.idleTimeoutMs;
  o["enrollWindowMs"] = config.enrollWindowMs;
  o["ledBrightness"] = config.ledBrightness;
  o["readerBeep"] = config.readerBeep;
  o["rainMode"] = config.rainMode;
  o["rainProb"] = config.rainProb;
  o["lat"] = config.lat;
  o["lon"] = config.lon;
  o["screenRotation"] = config.screenRotation;
  o["screenBrightness"] = config.screenBrightness;
  o["screenNightFrom"] = config.screenNightFrom;
  o["screenNightTo"] = config.screenNightTo;
  o["wifiConfigured"] = !config.wifiNets.empty();
  if (includeSecrets) {
    // 旧固件只认 wifiSsid/wifiPass，两种写法都写，回退固件也能连上
    if (!config.wifiNets.empty()) {
      o["wifiSsid"] = config.wifiNets[0].ssid;
      o["wifiPass"] = config.wifiNets[0].pass;
    }
    JsonArray nets = o["wifiNets"].to<JsonArray>();
    for (const auto& n : config.wifiNets) {
      JsonObject no = nets.add<JsonObject>();
      no["ssid"] = n.ssid; no["pass"] = n.pass;
    }
  }
}

bool Store::configFromJson(JsonObjectConst o, String& err) {
  Config c = config;
  auto getInt = [&](const char* key, int& dst, int lo, int hi) -> bool {
    if (!o[key].isNull()) {
      int v = o[key].as<int>();
      if (v < lo || v > hi) { err = String(key) + " 超出范围"; return false; }
      dst = v;
    }
    return true;
  };
  if (!o["hostname"].isNull()) c.hostname = o["hostname"].as<const char*>();
  if (!o["tz"].isNull()) c.tz = o["tz"].as<const char*>();
  if (!o["ntp"].isNull()) c.ntp = o["ntp"].as<const char*>();
  if (o["wifiNets"].is<JsonArrayConst>()) {
    c.wifiNets.clear();
    for (JsonObjectConst no : o["wifiNets"].as<JsonArrayConst>()) {
      String ssid = no["ssid"] | "";
      if (ssid.isEmpty() || (int)c.wifiNets.size() >= Config::MAX_WIFI) continue;
      c.wifiNets.push_back({ssid, String(no["pass"] | "")});
    }
  } else if (!o["wifiSsid"].isNull()) {
    String ssid = o["wifiSsid"].as<const char*>();
    if (!ssid.isEmpty()) c.rememberWifi(ssid, String(o["wifiPass"] | ""));
  }
  if (!getInt("cutoffHour", c.cutoffHour, 0, 23)) return false;
  if (!getInt("power", c.power, 0, 30)) return false;
  if (!getInt("pollIdleMs", c.pollIdleMs, 200, 60000)) return false;
  if (!getInt("pollCheckMs", c.pollCheckMs, 100, 5000)) return false;
  if (!getInt("checkWindowMs", c.checkWindowMs, 500, 30000)) return false;
  if (!getInt("checkMaxMs", c.checkMaxMs, 500, 60000)) return false;
  if (c.checkMaxMs < c.checkWindowMs) c.checkMaxMs = c.checkWindowMs;
  if (!o["continuousCheck"].isNull()) c.continuousCheck = o["continuousCheck"].as<bool>();
  if (!getInt("pollResultMs", c.pollResultMs, 100, 10000)) return false;
  if (!getInt("presentWindowMs", c.presentWindowMs, 500, 30000)) return false;
  if (!getInt("idleTimeoutMs", c.idleTimeoutMs, 1000, 600000)) return false;
  if (!getInt("enrollWindowMs", c.enrollWindowMs, 1000, 60000)) return false;
  if (!getInt("ledBrightness", c.ledBrightness, 0, 255)) return false;
  if (!o["readerBeep"].isNull()) c.readerBeep = o["readerBeep"].as<bool>();
  if (!o["rainMode"].isNull()) {
    String m = o["rainMode"].as<const char*>();
    if (m != "auto" && m != "on" && m != "off") { err = "rainMode 只能是 auto / on / off"; return false; }
    c.rainMode = m;
  }
  if (!getInt("rainProb", c.rainProb, 1, 100)) return false;
  if (!o["lat"].isNull()) { double v = o["lat"].as<double>(); if (v < -90 || v > 90) { err = "lat 超出范围"; return false; } c.lat = v; }
  if (!o["lon"].isNull()) { double v = o["lon"].as<double>(); if (v < -180 || v > 180) { err = "lon 超出范围"; return false; } c.lon = v; }
  if (!getInt("screenRotation", c.screenRotation, 0, 3)) return false;
  if (!getInt("screenBrightness", c.screenBrightness, 1, 100)) return false;
  if (!getInt("screenNightFrom", c.screenNightFrom, 0, 23)) return false;
  if (!getInt("screenNightTo", c.screenNightTo, 0, 23)) return false;
  if (c.hostname.isEmpty()) { err = "hostname 不能为空"; return false; }
  config = c;
  return true;
}

void Store::loadConfig() {
  config = Config();
  JsonDocument doc;
  if (!readJson(CONFIG_PATH, doc)) {
    Serial.println("[store] config.json missing, using defaults (no Wi-Fi)");
    return;
  }
  String err;
  if (!configFromJson(doc.as<JsonObjectConst>(), err)) Serial.printf("[store] config.json: %s\n", err.c_str());
}

bool Store::saveConfig() {
  JsonDocument doc;
  configToJson(doc.to<JsonObject>(), true);
  return writeJson(CONFIG_PATH, doc);
}
