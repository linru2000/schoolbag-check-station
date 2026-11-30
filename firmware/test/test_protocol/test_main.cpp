// RfProtocol 单元测试：全部用协议文档和厂家真机日志里的真实帧。
#include <unity.h>
#include <string.h>
#include <vector>
#include <string>
#include "RfProtocol.h"

using namespace rf;

// ---- 真实帧样本 ----
// 文档：查询版本命令
static const uint8_t CMD_QUERY_INFO[] = {0x52,0x46,0x00,0x00,0x00,0x40,0x00,0x00,0x28};
// 厂家日志：0x40 响应，固件 5.3.7，类型 7
static const uint8_t RSP_INFO_537[] = {0x52,0x46,0x01,0x00,0x00,0x40,0x00,0x0E,
  0x07,0x01,0x00, 0x07,0x01,0x00, 0x20,0x03,0x05,0x03,0x07, 0x21,0x01,0x07, 0xAE};
// 厂家日志：0x40 响应，固件 3.3.5，类型 6
static const uint8_t RSP_INFO_335[] = {0x52,0x46,0x01,0x00,0x00,0x40,0x00,0x0B,
  0x07,0x01,0x00, 0x20,0x03,0x03,0x03,0x05, 0x21,0x01,0x06, 0xBE};
// 厂家日志：0x42 查询工作参数响应
static const uint8_t RSP_WORK[] = {0x52,0x46,0x01,0x00,0x00,0x42,0x00,0x14,
  0x07,0x01,0x00,
  0x23,0x0F, 0x06,0x1E,0x03,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x01,0x00,0x01,
  0xAB};
// 文档：0x41 设置工作参数示例
static const uint8_t CMD_SET_WORK_DOC[] = {0x52,0x46,0x00,0x00,0x00,0x41,0x00,0x11,
  0x23,0x0F, 0x05,0x14,0x06,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x01,0x00,0x00,
  0xC1};
// 文档：0x80 标签上报示例（1 张标签，带 RSSI 和时间）
static const uint8_t NTF_TAG_DOC[] = {0x52,0x46,0x02,0x00,0x00,0x80,0x00,0x19,
  0x50,0x17, 0x01,0x0C,0xE2,0x00,0x00,0x17,0x02,0x17,0x01,0x99,0x23,0x90,0x21,0x7D,
             0x05,0x01,0xC3, 0x06,0x04,0x3D,0x00,0x00,0x00,
  0x4C};
// 文档：0x21/0x23 响应（状态成功）
static const uint8_t RSP_START[] = {0x52,0x46,0x01,0x00,0x00,0x21,0x00,0x03,0x07,0x01,0x00,0x3B};

struct Seen {
  std::vector<Frame> frames;        // 注意：params 指针只在回调期间有效，这里只记元数据
  std::vector<std::string> epcs;
  std::vector<int> rssi;
};

static std::string hex(const uint8_t* p, size_t n) {
  char buf[128];
  toHex(p, n, buf, sizeof(buf));
  return buf;
}

// ---- 校验与组帧 ----
void test_checksum_matches_doc_examples() {
  TEST_ASSERT_EQUAL_HEX8(0x28, checksum(CMD_QUERY_INFO, 8));
  TEST_ASSERT_EQUAL_HEX8(0xAE, checksum(RSP_INFO_537, sizeof(RSP_INFO_537) - 1));
  TEST_ASSERT_EQUAL_HEX8(0xAB, checksum(RSP_WORK, sizeof(RSP_WORK) - 1));
  TEST_ASSERT_EQUAL_HEX8(0xC1, checksum(CMD_SET_WORK_DOC, sizeof(CMD_SET_WORK_DOC) - 1));
  TEST_ASSERT_EQUAL_HEX8(0x4C, checksum(NTF_TAG_DOC, sizeof(NTF_TAG_DOC) - 1));
}

void test_build_simple_commands() {
  uint8_t out[16];
  TEST_ASSERT_EQUAL(9, buildFrame(out, sizeof(out), CODE_QUERY_INFO));
  TEST_ASSERT_EQUAL_HEX8_ARRAY(CMD_QUERY_INFO, out, 9);
  buildFrame(out, sizeof(out), CODE_START_INV); TEST_ASSERT_EQUAL_HEX8(0x47, out[8]);
  buildFrame(out, sizeof(out), CODE_INV_ONCE);  TEST_ASSERT_EQUAL_HEX8(0x46, out[8]);
  buildFrame(out, sizeof(out), CODE_STOP_INV);  TEST_ASSERT_EQUAL_HEX8(0x45, out[8]);
  buildFrame(out, sizeof(out), CODE_RESET);     TEST_ASSERT_EQUAL_HEX8(0x58, out[8]);
  TEST_ASSERT_EQUAL(0, buildFrame(out, 5, CODE_QUERY_INFO));  // 缓冲太小
}

void test_build_set_work_matches_doc() {
  WorkParams wp;
  wp.version = 0x05; wp.power = 0x14; wp.interval = 0x06; wp.mode = MODE_PASSIVE;
  wp.membank = 1; wp.startAddr = 0; wp.length = 0; wp.filterTime = 0;
  wp.addrHi = 0; wp.addrLo = 0; wp.beep = 1; wp.record = 0; wp.triggerTime = 1;
  wp.antHi = 0; wp.antLo = 0;
  uint8_t out[32];
  size_t n = wp.buildSetFrame(out, sizeof(out));
  TEST_ASSERT_EQUAL(sizeof(CMD_SET_WORK_DOC), n);
  TEST_ASSERT_EQUAL_HEX8_ARRAY(CMD_SET_WORK_DOC, out, n);
}

// ---- 解析 ----
void test_parse_device_info() {
  FrameParser p;
  DeviceInfo info;
  int got = 0;
  p.feed(RSP_INFO_537, sizeof(RSP_INFO_537), [&](const Frame& f) {
    TEST_ASSERT_EQUAL(FT_RSP, f.type);
    TEST_ASSERT_EQUAL_HEX8(CODE_QUERY_INFO, f.code);
    TEST_ASSERT_TRUE(info.parseFrame(f));
    ++got;
  });
  TEST_ASSERT_EQUAL(1, got);
  TEST_ASSERT_EQUAL(0, info.status);
  TEST_ASSERT_EQUAL(5, info.ver[0]); TEST_ASSERT_EQUAL(3, info.ver[1]); TEST_ASSERT_EQUAL(7, info.ver[2]);
  TEST_ASSERT_EQUAL(7, info.type);

  DeviceInfo info2;
  p.feed(RSP_INFO_335, sizeof(RSP_INFO_335), [&](const Frame& f) { info2.parseFrame(f); });
  TEST_ASSERT_EQUAL(3, info2.ver[0]); TEST_ASSERT_EQUAL(5, info2.ver[2]); TEST_ASSERT_EQUAL(6, info2.type);
}

void test_parse_work_params_from_real_log() {
  FrameParser p;
  WorkParams wp;
  bool ok = false;
  p.feed(RSP_WORK, sizeof(RSP_WORK), [&](const Frame& f) {
    TEST_ASSERT_EQUAL(0, statusOf(f));
    ok = wp.parseFrame(f);
  });
  TEST_ASSERT_TRUE(ok);
  TEST_ASSERT_EQUAL(0x06, wp.version);
  TEST_ASSERT_EQUAL(30, wp.power);
  TEST_ASSERT_EQUAL(3, wp.interval);
  TEST_ASSERT_EQUAL(MODE_PASSIVE, wp.mode);
  TEST_ASSERT_EQUAL(1, wp.membank);
  TEST_ASSERT_EQUAL(0, wp.filterTime);
  TEST_ASSERT_EQUAL(1, wp.beep);
  TEST_ASSERT_EQUAL(1, wp.triggerTime);
  TEST_ASSERT_EQUAL(0, wp.antHi); TEST_ASSERT_EQUAL(1, wp.antLo);

  // 回写：只改功率与蜂鸣器，其余照抄，序列化后应与原值一致
  uint8_t ser[WorkParams::SIZE];
  wp.serialize(ser);
  TEST_ASSERT_EQUAL_HEX8_ARRAY(RSP_WORK + 13, ser, WorkParams::SIZE);
}

void test_parse_single_tag_notify() {
  FrameParser p;
  Seen s;
  p.feed(NTF_TAG_DOC, sizeof(NTF_TAG_DOC), [&](const Frame& f) {
    TEST_ASSERT_EQUAL(FT_NOTIFY, f.type);
    TEST_ASSERT_EQUAL_HEX8(CODE_NOTIFY_TAG, f.code);
    forEachTag(f, [&](const TagInfo& t) {
      s.epcs.push_back(hex(t.epc, t.epcLen));
      s.rssi.push_back(t.hasRssi ? t.rssi : 999);
    });
  });
  TEST_ASSERT_EQUAL(1, s.epcs.size());
  TEST_ASSERT_EQUAL_STRING("E2000017021701992390217D", s.epcs[0].c_str());
  TEST_ASSERT_EQUAL(-61, s.rssi[0]);  // 0xC3
}

// 自造：一帧带 3 张标签的 0x80，以及一帧 0x22 响应里直接带 2 张标签
static size_t makeTagFrame(uint8_t* out, size_t cap, uint8_t code, uint8_t type, int nTags) {
  uint8_t params[200]; size_t pl = 0;
  for (int i = 0; i < nTags; ++i) {
    uint8_t epc[12] = {0xE2,0x80,0x68,0x94,0x00,0x00,0x50,0x0E,0x13,0x37,0x00,(uint8_t)i};
    params[pl++] = TLV_TAG; params[pl++] = 2 + 12 + 3;
    params[pl++] = TLV_EPC; params[pl++] = 12; memcpy(params + pl, epc, 12); pl += 12;
    params[pl++] = TLV_RSSI; params[pl++] = 1; params[pl++] = (uint8_t)(0xC0 + i);
  }
  return buildFrame(out, cap, code, params, pl, 0, type);
}

void test_multi_tag_in_one_frame() {
  uint8_t fr[256];
  size_t n = makeTagFrame(fr, sizeof(fr), CODE_NOTIFY_TAG, FT_NOTIFY, 3);
  TEST_ASSERT_TRUE(n > 0);
  FrameParser p; Seen s;
  p.feed(fr, n, [&](const Frame& f) {
    forEachTag(f, [&](const TagInfo& t) { s.epcs.push_back(hex(t.epc, t.epcLen)); s.rssi.push_back(t.rssi); });
  });
  TEST_ASSERT_EQUAL(3, s.epcs.size());
  TEST_ASSERT_EQUAL_STRING("E28068940000500E13370002", s.epcs[2].c_str());
  TEST_ASSERT_EQUAL(-62, s.rssi[2]);  // 0xC2

  // 0x22 响应帧形式
  n = makeTagFrame(fr, sizeof(fr), CODE_INV_ONCE, FT_RSP, 2);
  Seen s2;
  p.feed(fr, n, [&](const Frame& f) {
    TEST_ASSERT_EQUAL_HEX8(CODE_INV_ONCE, f.code);
    forEachTag(f, [&](const TagInfo& t) { s2.epcs.push_back(hex(t.epc, t.epcLen)); });
  });
  TEST_ASSERT_EQUAL(2, s2.epcs.size());
}

void test_resync_garbage_and_concatenated_frames() {
  FrameParser p;
  int codes[8]; int n = 0;
  auto cb = [&](const Frame& f) { if (n < 8) codes[n++] = f.code; };
  // 垃圾字节 + 半个假帧头 + 两帧粘连 + 垃圾
  const uint8_t junk1[] = {0x00, 0x52, 0x11, 0x52, 0x46, 0x01};
  p.feed(junk1, sizeof(junk1), cb);
  p.feed(RSP_START, sizeof(RSP_START), cb);
  p.feed(RSP_INFO_537, sizeof(RSP_INFO_537), cb);
  const uint8_t junk2[] = {0x52, 0x46};
  p.feed(junk2, sizeof(junk2), cb);
  TEST_ASSERT_EQUAL(2, n);
  TEST_ASSERT_EQUAL_HEX8(CODE_START_INV, codes[0]);
  TEST_ASSERT_EQUAL_HEX8(CODE_QUERY_INFO, codes[1]);
  TEST_ASSERT_TRUE(p.dropped() > 0);
}

void test_bad_checksum_is_skipped_then_recovers() {
  FrameParser p;
  int n = 0;
  auto cb = [&](const Frame&) { ++n; };
  uint8_t bad[sizeof(RSP_WORK)];
  memcpy(bad, RSP_WORK, sizeof(bad));
  bad[sizeof(bad) - 1] ^= 0xFF;          // 破坏校验
  p.feed(bad, sizeof(bad), cb);
  TEST_ASSERT_EQUAL(0, n);
  p.feed(RSP_WORK, sizeof(RSP_WORK), cb);
  TEST_ASSERT_EQUAL(1, n);
}

void test_frame_split_across_feeds() {
  FrameParser p;
  int n = 0;
  auto cb = [&](const Frame& f) { ++n; TEST_ASSERT_EQUAL(0x19, f.plen); };
  p.feed(NTF_TAG_DOC, 5, cb);
  TEST_ASSERT_EQUAL(0, n);
  p.feed(NTF_TAG_DOC + 5, 10, cb);
  TEST_ASSERT_EQUAL(0, n);
  p.feed(NTF_TAG_DOC + 15, sizeof(NTF_TAG_DOC) - 15, cb);
  TEST_ASSERT_EQUAL(1, n);
  TEST_ASSERT_EQUAL(0, p.pending());
}

void test_tlv_iter_stops_on_overrun() {
  const uint8_t bad[] = {0x01, 0x10, 0xAA};  // 声称 16 字节，只有 1 字节
  TlvIter it(bad, sizeof(bad));
  TlvItem t;
  TEST_ASSERT_FALSE(it.next(t));
}

void test_to_hex() {
  const uint8_t b[] = {0x0A, 0xFF, 0x00};
  char out[8];
  TEST_ASSERT_EQUAL(6, toHex(b, 3, out, sizeof(out)));
  TEST_ASSERT_EQUAL_STRING("0AFF00", out);
  TEST_ASSERT_EQUAL(4, toHex(b, 3, out, 5));  // 截断
  TEST_ASSERT_EQUAL_STRING("0AFF", out);
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_checksum_matches_doc_examples);
  RUN_TEST(test_build_simple_commands);
  RUN_TEST(test_build_set_work_matches_doc);
  RUN_TEST(test_parse_device_info);
  RUN_TEST(test_parse_work_params_from_real_log);
  RUN_TEST(test_parse_single_tag_notify);
  RUN_TEST(test_multi_tag_in_one_frame);
  RUN_TEST(test_resync_garbage_and_concatenated_frames);
  RUN_TEST(test_bad_checksum_is_skipped_then_recovers);
  RUN_TEST(test_frame_split_across_feeds);
  RUN_TEST(test_tlv_iter_stops_on_overrun);
  RUN_TEST(test_to_hex);
  return UNITY_END();
}
