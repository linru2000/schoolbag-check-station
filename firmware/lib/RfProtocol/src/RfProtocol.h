// RfProtocol — 超频汇 UHF 读写器串口协议（CPH-305F 等）的帧封装与解析。
// 纯 C++17，不依赖 Arduino，可在 Mac 上单元测试。
//
// 帧格式：'R' 'F' | type(1) | addr(2, 大端) | code(1) | plen(2, 大端) | params(plen) | checksum(1)
//   type: 0 命令, 1 响应, 2 通知
//   checksum: 从 'R' 到 checksum 前所有字节求和(8bit)，取反加一
// params 为 TLV 序列：type(1) len(1) value(len)，可嵌套（0x50 Tag TLV 内含 0x01 EPC、0x05 RSSI...）
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace rf {

constexpr uint8_t HDR0 = 0x52;  // 'R'
constexpr uint8_t HDR1 = 0x46;  // 'F'
constexpr size_t  HEADER_LEN = 8;  // 到 params 之前的字节数
constexpr size_t  MIN_FRAME  = 9;  // 无参数帧长度

enum FrameType : uint8_t { FT_CMD = 0, FT_RSP = 1, FT_NOTIFY = 2 };

enum Code : uint8_t {
  CODE_RESET        = 0x10,
  CODE_FACTORY      = 0x12,
  CODE_START_INV    = 0x21,
  CODE_INV_ONCE     = 0x22,
  CODE_STOP_INV     = 0x23,
  CODE_QUERY_INFO   = 0x40,
  CODE_SET_WORK     = 0x41,
  CODE_QUERY_WORK   = 0x42,
  CODE_SET_SINGLE   = 0x48,
  CODE_QUERY_SINGLE = 0x49,
  CODE_NOTIFY_TAG   = 0x80,
  CODE_NOTIFY_OFFLINE_TAG = 0x81,
};

enum TlvType : uint8_t {
  TLV_EPC      = 0x01,
  TLV_USER     = 0x02,
  TLV_TID      = 0x04,
  TLV_RSSI     = 0x05,
  TLV_TIME     = 0x06,
  TLV_STATUS   = 0x07,
  TLV_SW_VER   = 0x20,
  TLV_DEV_TYPE = 0x21,
  TLV_WORK     = 0x23,
  TLV_SINGLE   = 0x26,
  TLV_TAG      = 0x50,
};

enum WorkMode : uint8_t { MODE_ACTIVE = 0, MODE_PASSIVE = 1, MODE_TRIGGER = 2 };

// ---- 基础 ----
uint8_t checksum(const uint8_t* p, size_t n);

// 组帧到 out；返回帧长度，缓冲不够返回 0。
size_t buildFrame(uint8_t* out, size_t cap, uint8_t code,
                  const uint8_t* params = nullptr, size_t plen = 0,
                  uint16_t addr = 0, uint8_t type = FT_CMD);

// 把字节转成大写十六进制字符串（无分隔），返回写入的字符数（不含结尾 0）。
size_t toHex(const uint8_t* p, size_t n, char* out, size_t cap);

// ---- 解析结果（都是指向解析缓冲区的视图，回调结束后失效）----
struct Frame {
  uint8_t        type;
  uint16_t       addr;
  uint8_t        code;
  const uint8_t* params;
  uint16_t       plen;
};

struct TlvItem {
  uint8_t        type;
  uint8_t        len;
  const uint8_t* val;
};

class TlvIter {
 public:
  TlvIter(const uint8_t* p, size_t n) : p_(p), n_(n), pos_(0) {}
  bool next(TlvItem& out);
 private:
  const uint8_t* p_;
  size_t n_, pos_;
};

// 在 TLV 序列里找第一个指定类型
bool findTlv(const uint8_t* p, size_t n, uint8_t type, TlvItem& out);

// 0x23 工作参数（15 字节）
struct WorkParams {
  static constexpr size_t SIZE = 15;
  uint8_t version     = 6;   // 真机回读为 0x06；写回时照抄读到的值
  uint8_t power       = 20;  // dBm, 0~30
  uint8_t interval    = 5;   // ×10ms
  uint8_t mode        = MODE_PASSIVE;
  uint8_t membank     = 1;   // 1 = EPC
  uint8_t startAddr   = 0;
  uint8_t length      = 0;
  uint8_t filterTime  = 0;   // 秒，0 = 不过滤
  uint8_t addrHi      = 0;
  uint8_t addrLo      = 0;
  uint8_t beep        = 0;
  uint8_t record      = 0;
  uint8_t triggerTime = 0;
  uint8_t antHi       = 0;
  uint8_t antLo       = 1;

  bool parse(const uint8_t* p, size_t n);        // p 指向 15 字节值
  bool parseFrame(const Frame& f);               // 从 0x42 响应帧里找 0x23 TLV
  void serialize(uint8_t out[SIZE]) const;
  // 生成 0x41 设置命令帧
  size_t buildSetFrame(uint8_t* out, size_t cap, uint16_t addr = 0) const;
};

// 0x40 响应
struct DeviceInfo {
  uint8_t status = 0xFF;
  uint8_t ver[3] = {0, 0, 0};
  uint8_t type   = 0;
  bool parseFrame(const Frame& f);
};

// 响应帧里的状态码（第一个 0x07 TLV），没有返回 -1
int statusOf(const Frame& f);

struct TagInfo {
  const uint8_t* epc;
  uint8_t        epcLen;
  bool           hasRssi;
  int8_t         rssi;
};

// 遍历帧里的标签（0x80 通知或 0x22 响应，一帧可含多个 0x50 TLV）。
// cb(const TagInfo&) ；返回标签数。
template <typename F>
size_t forEachTag(const Frame& f, F&& cb) {
  size_t count = 0;
  TlvIter it(f.params, f.plen);
  TlvItem t;
  while (it.next(t)) {
    if (t.type == TLV_TAG) {
      TagInfo info{nullptr, 0, false, 0};
      TlvIter inner(t.val, t.len);
      TlvItem s;
      while (inner.next(s)) {
        if (s.type == TLV_EPC) { info.epc = s.val; info.epcLen = s.len; }
        else if (s.type == TLV_RSSI && s.len >= 1) { info.hasRssi = true; info.rssi = (int8_t)s.val[0]; }
      }
      if (info.epc && info.epcLen) { cb(info); ++count; }
    } else if (t.type == TLV_EPC && t.len) {
      // 容错：个别固件可能直接平铺 EPC TLV
      TagInfo info{t.val, t.len, false, 0};
      cb(info); ++count;
    }
  }
  return count;
}

// ---- 流式解析器 ----
// 逐字节喂入；每凑齐并校验通过一帧就回调 cb(const Frame&)。
// 容错策略同厂家 Java SDK：帧头不对 / 长度异常 / 校验失败 → 丢弃一个字节重新同步。
class FrameParser {
 public:
  static constexpr size_t BUF = 600;

  template <typename F>
  void feed(uint8_t b, F&& cb) {
    if (len_ >= BUF) { dropFront(1); ++dropped_; }
    buf_[len_++] = b;
    process(cb);
  }

  template <typename F>
  void feed(const uint8_t* p, size_t n, F&& cb) {
    for (size_t i = 0; i < n; ++i) feed(p[i], cb);
  }

  void     reset() { len_ = 0; }
  uint32_t dropped() const { return dropped_; }
  size_t   pending() const { return len_; }

 private:
  template <typename F>
  void process(F&& cb) {
    for (;;) {
      // 同步到帧头
      while (len_ >= 1 && buf_[0] != HDR0) { dropFront(1); ++dropped_; }
      if (len_ < 2) return;
      if (buf_[1] != HDR1) { dropFront(1); ++dropped_; continue; }
      if (len_ < MIN_FRAME) return;
      size_t plen = ((size_t)buf_[6] << 8) | buf_[7];
      if (plen + MIN_FRAME > BUF) { dropFront(1); ++dropped_; continue; }
      size_t total = plen + MIN_FRAME;
      if (len_ < total) return;  // 等更多字节
      if (checksum(buf_, total - 1) != buf_[total - 1]) { dropFront(1); ++dropped_; continue; }
      Frame f;
      f.type   = buf_[2];
      f.addr   = ((uint16_t)buf_[3] << 8) | buf_[4];
      f.code   = buf_[5];
      f.params = buf_ + HEADER_LEN;
      f.plen   = (uint16_t)plen;
      cb(f);
      dropFront(total);
    }
  }
  void dropFront(size_t n);

  uint8_t  buf_[BUF];
  size_t   len_ = 0;
  uint32_t dropped_ = 0;
};

}  // namespace rf
