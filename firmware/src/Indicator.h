// Indicator — WS2812 状态灯，非阻塞动画。两种形态由 LED_COUNT 决定：
//   LED_COUNT == 1：开发板板载的那一颗 RGB 灯，用颜色和闪法区分状态（见 Indicator.cpp 的 renderSingle）
//   LED_COUNT >= 9：外接灯条（1~3 绿 / 4~6 黄 / 7~9 红；结果态第 5 颗蓝闪 = 缺雨具）
// 板载灯的数据脚 DevKitC-1 v1.0 是 GPIO48、v1.1 是 GPIO38，分不清就定义 LED_PIN2，两个脚发同样的数据。
// 单颗灯不走 Adafruit_NeoPixel 的 show()，而是用内核的 rgbLedWrite()：Adafruit 的 ESP32 实现全局只留一个 RMT 通道，
// 两个对象用不同引脚时每次 show() 都要把 RMT 驱动卸载再重装；闪烁时每秒 8 次，会把系统搞崩（随机崩溃、中断看门狗复位，
// 2026-11-24 查到）。rgbLedWrite() 每个引脚各占一个通道，初始化一次就一直留着。Adafruit 对象在单灯模式下只当像素缓冲用。
#pragma once
#include <Arduino.h>
#include <Adafruit_NeoPixel.h>

class Indicator {
 public:
  void begin(uint8_t brightness);
  void loop();

  void idle();                    // 待机：4~6 黄
  void checking();                // 4~6 黄色闪烁
  void enroll();                  // 紫色呼吸
  // 结果：都齐 → 只亮绿；只缺书 → 红闪+绿亮；只缺日常物品 → 绿闪+红亮；书和日常物品都缺 → 只亮红
  // 缺雨具（预报有雨却没带）：在上面的基础上第 5 颗蓝色闪烁
  void showResult(bool missBook, bool missDaily, bool missRain = false);
  void setBrightness(uint8_t b);
  void selfTest();                // 非阻塞自检：红/绿/蓝/白各 1 秒，再逐颗点亮，结束自动回待机
  void stopSelfTest();            // 中途停止
  void allOff();                  // 诊断：全部熄灭并保持，不再发送任何数据
  void setMuted(bool m) { muted_ = m; }   // 诊断：完全不往灯上发数据（不碰 RMT）
  bool selfTesting() const { return pattern_ == P_TEST; }

  // 调试：最近实际发给灯带的帧（只记录三组亮灭状态有变化的时刻）
  struct Event { uint32_t ms; uint8_t pattern; bool g, y, r, b; };   // 灯条：三组亮灭 + 第 5 颗蓝；单颗灯：当前是绿/黄/红/蓝（紫算蓝）
  static const int LOG_N = 48;
  int          logCount() const { return logCount_; }
  const Event& logAt(int i) const { return log_[(logHead_ + LOG_N - logCount_ + i) % LOG_N]; }

 private:
  enum Pattern { P_OFF, P_SPIN, P_PULSE, P_RESULT, P_TEST, P_DARK };
  void fill(uint32_t c);
  void render();
  void renderSingle(uint32_t t);  // 单颗灯的画法
  void showIfChanged();           // 只有像素数据变化才真正发送，避免 Wi-Fi 干扰下频繁刷新闪烁

  Adafruit_NeoPixel strip_{LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800};
  Pattern  pattern_ = P_OFF;
  uint32_t patternStart_ = 0;
  bool     missBook_ = false;
  bool     missDaily_ = false;
  bool     missRain_ = false;
  uint32_t lastRender_ = 0;
  uint8_t  shadow_[LED_COUNT * 3] = {0};
  bool     shadowValid_ = false;
  bool     muted_ = false;
  Event    log_[LOG_N];
  int      logHead_ = 0, logCount_ = 0;
  uint8_t  lastFlags_ = 0xFF;

};
