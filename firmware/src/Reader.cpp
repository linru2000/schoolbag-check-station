#include "Reader.h"

using namespace rf;

void Reader::begin(HardwareSerial& ser, int rxPin, int txPin, uint32_t baud) {
  ser_ = &ser;
  ser_->begin(baud, SERIAL_8N1, rxPin, txPin);
  ser_->setRxBufferSize(1024);
  parser_.reset();
}

void Reader::sendRaw(const uint8_t* p, size_t n) {
  if (!ser_) return;
  ser_->write(p, n);
  ser_->flush();
}

void Reader::send(uint8_t code, const uint8_t* params, size_t plen) {
  uint8_t buf[64];
  size_t n = buildFrame(buf, sizeof(buf), code, params, plen);
  if (n) sendRaw(buf, n);
}

void Reader::handleFrame(const Frame& f) {
  ++rxFrames_;
  lastFrameMs_ = millis();
  bool tagFrame = (f.type == FT_NOTIFY && (f.code == CODE_NOTIFY_TAG || f.code == CODE_NOTIFY_OFFLINE_TAG)) ||
                  (f.type == FT_RSP && f.code == CODE_INV_ONCE);
  if (!tagFrame) return;
  uint32_t now = millis();
  unsigned n = 0;
  forEachTag(f, [&](const TagInfo& t) {
    char hex[80];
    toHex(t.epc, t.epcLen, hex, sizeof(hex));
    lastSeen_[hex] = now;
    lastTagMs_ = now;
    ++n;
  });
  ++tagFrames_;
  tagsTotal_ += n;
  if (n > maxTagsPerFrame_) maxTagsPerFrame_ = n;
}

void Reader::poll() {
  if (!ser_) return;
  int guard = 2048;
  while (ser_->available() && guard-- > 0) {
    uint8_t b = (uint8_t)ser_->read();
    parser_.feed(b, [this](const Frame& f) { handleFrame(f); });
  }
  uint32_t now = millis();
  if (now - lastPrune_ > 10000) { lastPrune_ = now; pruneOld(); }
}

void Reader::pruneOld() {
  uint32_t now = millis();
  for (auto it = lastSeen_.begin(); it != lastSeen_.end();) {
    if (now - it->second > 120000) it = lastSeen_.erase(it);
    else ++it;
  }
}

std::set<std::string> Reader::present(uint32_t windowMs) const {
  std::set<std::string> out;
  uint32_t now = millis();
  for (const auto& kv : lastSeen_) if (now - kv.second <= windowMs) out.insert(kv.first);
  return out;
}

bool Reader::transact(uint8_t code, const uint8_t* params, size_t plen, uint32_t timeoutMs,
                      const std::function<void(const Frame&)>& onRsp) {
  send(code, params, plen);
  uint32_t t0 = millis();
  bool got = false;
  while (millis() - t0 < timeoutMs && !got) {
    while (ser_->available() && !got) {
      uint8_t b = (uint8_t)ser_->read();
      parser_.feed(b, [&](const Frame& f) {
        if (f.type == FT_RSP && f.code == code) { onRsp(f); got = true; }
        else handleFrame(f);
      });
    }
    if (!got) delay(2);
  }
  return got;
}

bool Reader::handshake(uint32_t timeoutMs, int retries) {
  for (int i = 0; i < retries; ++i) {
    bool parsed = false;
    bool got = transact(CODE_QUERY_INFO, nullptr, 0, timeoutMs, [&](const Frame& f) {
      parsed = info_.parseFrame(f);
    });
    if (got && parsed) {
      ok_ = true;
      Serial.printf("[reader] firmware %s, device type %u\n", firmware().c_str(), info_.type);
      return true;
    }
    Serial.printf("[reader] handshake attempt %d failed\n", i + 1);
  }
  ok_ = false;
  return false;
}

bool Reader::configure(uint8_t powerDbm, bool beep, uint32_t timeoutMs) {
  if (powerDbm > 30) powerDbm = 30;
  send(CODE_STOP_INV);   // ESP32 在检查中途复位时模块可能还在连续盘存，先停掉
  streaming_ = false;
  delay(50);
  bool parsed = false;
  bool got = transact(CODE_QUERY_WORK, nullptr, 0, timeoutMs, [&](const Frame& f) {
    parsed = params_.parseFrame(f);
  });
  if (!got || !parsed) {
    Serial.println("[reader] query work params failed, using defaults");
    params_ = WorkParams();  // version 6 等默认值
  }
  Serial.printf("[reader] current: power=%u mode=%u interval=%u filter=%u beep=%u\n",
                params_.power, params_.mode, params_.interval, params_.filterTime, params_.beep);
  bool changed = params_.power != powerDbm || params_.mode != MODE_PASSIVE || params_.interval != 5 ||
                 params_.filterTime != 0 || params_.membank != 1 || params_.beep != (beep ? 1 : 0);
  if (!changed) return true;
  params_.power = powerDbm;
  params_.mode = MODE_PASSIVE;
  params_.interval = 5;   // 连续盘存时的读卡周期 50ms（出厂 300ms）
  params_.filterTime = 0;
  params_.membank = 1;
  params_.startAddr = 0;
  params_.length = 0;
  params_.beep = beep ? 1 : 0;  // 模块自带的蜂鸣器（设置页"读写模块蜂鸣器"）
  uint8_t frame[40];
  size_t n = params_.buildSetFrame(frame, sizeof(frame));
  int status = -1;
  sendRaw(frame, n);
  uint32_t t0 = millis();
  bool got2 = false;
  while (millis() - t0 < timeoutMs && !got2) {
    while (ser_->available() && !got2) {
      uint8_t b = (uint8_t)ser_->read();
      parser_.feed(b, [&](const Frame& f) {
        if (f.type == FT_RSP && f.code == CODE_SET_WORK) { status = statusOf(f); got2 = true; }
        else handleFrame(f);
      });
    }
    if (!got2) delay(2);
  }
  Serial.printf("[reader] set work params → %s (status %d)\n", got2 ? "rsp" : "timeout", status);
  return got2 && status == 0;
}

void Reader::requestInventoryOnce() { send(CODE_INV_ONCE); }
void Reader::startInventory() { if (!streaming_) { send(CODE_START_INV); streaming_ = true; } }
void Reader::stopInventory()  { if (streaming_)  { send(CODE_STOP_INV);  streaming_ = false; } }

String Reader::firmware() const {
  char buf[16];
  snprintf(buf, sizeof(buf), "%u.%u.%u", info_.ver[0], info_.ver[1], info_.ver[2]);
  return buf;
}
