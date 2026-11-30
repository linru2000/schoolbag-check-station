// Screen — 1.28 寸圆屏（GC9A01，240×240，SPI）：状态、天气、缺的物品。
// 画面分 4 条 240×60 的带，用一块 16 位 Sprite 逐条渲染再推到屏上：不闪屏、不占 115KB 整屏缓冲，
// 每次 loop() 只画一条（约 10ms），不拖慢读写器轮询和灯。内容签名没变就不重画。
// 没定义 SCREEN_ENABLED 时全部是空实现（esp32dev 环境、没接屏的板子都能跑）。
#pragma once
#include <Arduino.h>
#include <string>
#include <vector>

struct ScreenView {
  enum Mode { IDLE, CHECKING, RESULT, ENROLL };
  Mode mode = IDLE;
  char timeStr[8] = "--:--";       // "07:42"
  bool timeSynced = false;
  std::string targetLabel;         // "明天 · 周一"
  // 目标日天气
  bool  wxKnown = false;           // 有预报
  bool  wxFetching = false;        // 还没有预报，正在取或马上重试（显示"获取中"）
  bool  rain = false;              // 算下雨天（已含 rainMode on/off）
  std::string rainMode = "auto";
  int   prob = -1;
  float tmin = NAN, tmax = NAN;    // 温度环用
  // 检查结果
  bool haveResult = false;
  bool complete = false;
  std::vector<std::string> missing;  // 缺的课本/物品名
  bool rainNeeded = false;
  bool rainMissing = false;
  std::vector<std::string> rainGear; // 登记过的雨具名（缺雨具时提示"任带一件"）
  int requiredCount = 0;
  int presentCount = 0;
  int enrollCandidates = 0;
  std::string netHint;             // 底部小字：刚连上网/时钟没对好时显示 IP，试连 Wi-Fi 时显示"正在连接 xxx"
  // 热点模式（连不上任何已知 Wi-Fi）：待机画面下半部分改成连接指引
  std::string apSsid, apPass, apIp;

  std::string signature() const;   // 画面内容的摘要，变了才重画
};

#ifdef SCREEN_ENABLED
#include <LovyanGFX.hpp>
#endif

class Screen {
 public:
  static const int W = 240, H = 240, BANDS = 4, BAND_H = 60;

  void begin(int rotation);
  void setRotation(int r);
  void setBacklight(uint8_t pct);   // 0~100
  uint8_t backlight() const { return backlight_; }
  bool ok() const { return ok_; }

  void show(const ScreenView& v);   // 更新内容（签名变了才标记重画）
  void loop();                      // 每次最多画一条带；检查中的转圈和缺太多时的翻页在这里推进

  // 排查用：把当前画面的第 band 条渲染进 240×60 的 RGB565 缓冲（GET /api/screen.bmp）。
  // 可以从网络任务里调：用单独的一块 Sprite，和主循环的渲染之间用互斥量隔开。
  bool renderBandTo(uint16_t* out, int band);

 private:
#ifdef SCREEN_ENABLED
  class Device;
  Device*       dev_ = nullptr;
  lgfx::LGFX_Sprite* spr_ = nullptr;       // 主循环推屏用
  lgfx::LGFX_Sprite* shotSpr_ = nullptr;   // 截图用（第一次截图时才分配）
  // 一次渲染用的快照：截图跨 4 条带要 1 秒多，中途状态/转圈相位变了画面会错位，所以按快照画
  struct Frame { ScreenView v; int spin = 0; int page = 0; };
  Frame     cur_;    // 主循环推屏用（每轮第 0 条带时从 view_ 取）
  Frame     shot_;   // 截图用
  void renderBand(lgfx::LGFX_Sprite& spr, int band, const Frame& f);   // 画到 spr（y 偏移 -band*60）
  void drawFrame(lgfx::LovyanGFX& g, int oy, const Frame& f);          // 整幅画面，g 的 (0,0) 对应屏上 (0,oy)
  void drawRing(lgfx::LovyanGFX& g, int oy, uint32_t color);
  void drawTempRing(lgfx::LovyanGFX& g, int oy, const ScreenView& v);
  void drawSpinnerRing(lgfx::LovyanGFX& g, int oy, int spin);
  void drawText(lgfx::LovyanGFX& g, int oy, const char* s, int x, int y, const lgfx::IFont* font, uint32_t color, float size = 1.0f);
  void drawWeatherLine(lgfx::LovyanGFX& g, int oy, int y, const ScreenView& v);
#endif
  ScreenView view_;
  void*    mu_ = nullptr;           // SemaphoreHandle_t：保护 view_ 和渲染
  std::string sig_;
  bool ok_ = false;
  uint8_t backlight_ = 0;
  int  dirtyBand_ = BANDS;          // < BANDS：下一条要画的带
  uint32_t lastAnimMs_ = 0;
  uint32_t pageMs_ = 0;
  int  page_ = 0;
  int  spin_ = 0;                   // 检查中转圈的相位（度）
};
