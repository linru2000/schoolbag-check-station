#include "RfProtocol.h"
#include <string.h>

namespace rf {

uint8_t checksum(const uint8_t* p, size_t n) {
  uint8_t sum = 0;
  for (size_t i = 0; i < n; ++i) sum = (uint8_t)(sum + p[i]);
  return (uint8_t)(~sum + 1);
}

size_t buildFrame(uint8_t* out, size_t cap, uint8_t code,
                  const uint8_t* params, size_t plen, uint16_t addr, uint8_t type) {
  size_t total = MIN_FRAME + plen;
  if (cap < total || plen > 0xFFFF) return 0;
  out[0] = HDR0;
  out[1] = HDR1;
  out[2] = type;
  out[3] = (uint8_t)(addr >> 8);
  out[4] = (uint8_t)(addr & 0xFF);
  out[5] = code;
  out[6] = (uint8_t)(plen >> 8);
  out[7] = (uint8_t)(plen & 0xFF);
  if (plen) memcpy(out + HEADER_LEN, params, plen);
  out[total - 1] = checksum(out, total - 1);
  return total;
}

size_t toHex(const uint8_t* p, size_t n, char* out, size_t cap) {
  static const char* D = "0123456789ABCDEF";
  size_t w = 0;
  for (size_t i = 0; i < n && w + 2 < cap; ++i) {
    out[w++] = D[p[i] >> 4];
    out[w++] = D[p[i] & 0xF];
  }
  if (cap) out[w] = 0;
  return w;
}

bool TlvIter::next(TlvItem& out) {
  if (pos_ + 2 > n_) return false;
  uint8_t type = p_[pos_];
  uint8_t len  = p_[pos_ + 1];
  if (pos_ + 2 + len > n_) return false;  // 长度越界：停止
  out.type = type;
  out.len  = len;
  out.val  = p_ + pos_ + 2;
  pos_ += 2 + len;
  return true;
}

bool findTlv(const uint8_t* p, size_t n, uint8_t type, TlvItem& out) {
  TlvIter it(p, n);
  TlvItem t;
  while (it.next(t)) {
    if (t.type == type) { out = t; return true; }
  }
  return false;
}

bool WorkParams::parse(const uint8_t* p, size_t n) {
  if (n < SIZE) return false;
  version = p[0];  power = p[1];  interval = p[2];  mode = p[3];
  membank = p[4];  startAddr = p[5];  length = p[6];  filterTime = p[7];
  addrHi = p[8];   addrLo = p[9];     beep = p[10];   record = p[11];
  triggerTime = p[12]; antHi = p[13]; antLo = p[14];
  return true;
}

bool WorkParams::parseFrame(const Frame& f) {
  TlvItem t;
  if (!findTlv(f.params, f.plen, TLV_WORK, t)) return false;
  return parse(t.val, t.len);
}

void WorkParams::serialize(uint8_t out[SIZE]) const {
  out[0] = version;  out[1] = power;  out[2] = interval;  out[3] = mode;
  out[4] = membank;  out[5] = startAddr;  out[6] = length;  out[7] = filterTime;
  out[8] = addrHi;   out[9] = addrLo;  out[10] = beep;  out[11] = record;
  out[12] = triggerTime; out[13] = antHi; out[14] = antLo;
}

size_t WorkParams::buildSetFrame(uint8_t* out, size_t cap, uint16_t addr) const {
  uint8_t tlv[2 + SIZE];
  tlv[0] = TLV_WORK;
  tlv[1] = SIZE;
  serialize(tlv + 2);
  return buildFrame(out, cap, CODE_SET_WORK, tlv, sizeof(tlv), addr);
}

int statusOf(const Frame& f) {
  TlvItem t;
  if (findTlv(f.params, f.plen, TLV_STATUS, t) && t.len >= 1) return t.val[0];
  return -1;
}

bool DeviceInfo::parseFrame(const Frame& f) {
  TlvIter it(f.params, f.plen);
  TlvItem t;
  bool gotVer = false;
  while (it.next(t)) {
    if (t.type == TLV_STATUS && t.len >= 1 && status == 0xFF) status = t.val[0];
    else if (t.type == TLV_SW_VER && t.len >= 3) { ver[0] = t.val[0]; ver[1] = t.val[1]; ver[2] = t.val[2]; gotVer = true; }
    else if (t.type == TLV_DEV_TYPE && t.len >= 1) type = t.val[0];
  }
  return gotVer;
}

void FrameParser::dropFront(size_t n) {
  if (n >= len_) { len_ = 0; return; }
  memmove(buf_, buf_ + n, len_ - n);
  len_ -= n;
}

}  // namespace rf
