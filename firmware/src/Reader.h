// Reader — 通过 UART2 驱动 CPH-305F：握手、设参数、单次盘存轮询、维护"最近看到的标签"表
#pragma once
#include <Arduino.h>
#include <map>
#include <set>
#include <string>
#include <functional>
#include "RfProtocol.h"

class Reader {
 public:
  void begin(HardwareSerial& ser, int rxPin, int txPin, uint32_t baud = 115200);

  // 上电流程（阻塞，带超时）
  bool handshake(uint32_t timeoutMs = 1500, int retries = 3);        // 0x40
  bool configure(uint8_t powerDbm, bool beep = false, uint32_t timeoutMs = 1500);   // 0x42 → 改 → 0x41；beep = 模块自带蜂鸣器

  void requestInventoryOnce();   // 发 0x22（非阻塞）
  void startInventory();         // 发 0x21 连续盘存：模块自己不停盘存并主动上报，直到 0x23
  void stopInventory();          // 发 0x23
  bool streaming() const { return streaming_; }
  void poll();                   // 收串口、解析、更新标签表；主循环里一直调

  // 最近 windowMs 内读到的标签 EPC（大写十六进制）
  std::set<std::string> present(uint32_t windowMs) const;
  uint32_t lastTagMillis() const { return lastTagMs_; }
  uint32_t lastSeenOf(const std::string& epc) const { auto it = lastSeen_.find(epc); return it == lastSeen_.end() ? 0 : it->second; }
  uint32_t lastFrameMillis() const { return lastFrameMs_; }
  bool     anyTagSince(uint32_t sinceMs) const { return lastTagMs_ != 0 && lastTagMs_ >= sinceMs; }
  void     forget() { lastSeen_.clear(); }

  bool            ok() const { return ok_; }
  String          firmware() const;
  uint8_t         deviceType() const { return info_.type; }
  const rf::WorkParams& params() const { return params_; }
  uint32_t        rxFrames() const { return rxFrames_; }
  uint32_t        tagFrames() const { return tagFrames_; }        // 标签帧数
  uint32_t        tagsTotal() const { return tagsTotal_; }        // 标签帧里累计的标签条数
  unsigned        maxTagsPerFrame() const { return maxTagsPerFrame_; }
  uint32_t        droppedBytes() const { return parser_.dropped(); }

 private:
  void send(uint8_t code, const uint8_t* params = nullptr, size_t plen = 0);
  void sendRaw(const uint8_t* p, size_t n);
  bool transact(uint8_t code, const uint8_t* params, size_t plen, uint32_t timeoutMs,
                const std::function<void(const rf::Frame&)>& onRsp);
  void handleFrame(const rf::Frame& f);
  void pruneOld();

  HardwareSerial* ser_ = nullptr;
  rf::FrameParser parser_;
  rf::DeviceInfo  info_;
  rf::WorkParams  params_;
  bool            ok_ = false;
  std::map<std::string, uint32_t> lastSeen_;   // EPC → millis
  uint32_t lastTagMs_ = 0;
  uint32_t lastFrameMs_ = 0;
  uint32_t rxFrames_ = 0;
  bool     streaming_ = false;
  uint32_t tagFrames_ = 0;
  uint32_t tagsTotal_ = 0;
  unsigned maxTagsPerFrame_ = 0;
  uint32_t lastPrune_ = 0;
};
