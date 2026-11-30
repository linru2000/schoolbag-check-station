#include "Indicator.h"
#include <string.h>

void Indicator::begin(uint8_t brightness) {
  if (muted_) return;
  strip_.setBrightness(brightness);
  if (LED_COUNT > 1) {
    strip_.begin();
    strip_.show();
  }
  idle();
}

void Indicator::setBrightness(uint8_t b) {
  strip_.setBrightness(b);
  shadowValid_ = false;
}


void Indicator::fill(uint32_t c) {
  for (int i = 0; i < LED_COUNT; ++i) strip_.setPixelColor(i, c);
}

void Indicator::idle()     { pattern_ = P_OFF;   patternStart_ = millis(); render(); }
void Indicator::checking() { pattern_ = P_SPIN;  patternStart_ = millis(); render(); }
void Indicator::enroll()   { pattern_ = P_PULSE; patternStart_ = millis(); render(); }

void Indicator::showResult(bool missBook, bool missDaily, bool missRain) {
  patternStart_ = millis();
  pattern_ = P_RESULT;
  missBook_ = missBook;
  missDaily_ = missDaily;
  missRain_ = missRain;
  render();
}


void Indicator::selfTest() {
  Serial.printf("[led] self-test start: GPIO%d x %d, 红/绿/蓝/白各 1s → 逐颗点亮（按 x 停止）\n", LED_PIN, LED_COUNT);
  pattern_ = P_TEST;
  patternStart_ = millis();
  render();
}

void Indicator::allOff() { pattern_ = P_DARK; patternStart_ = millis(); render(); }

void Indicator::stopSelfTest() {
  if (pattern_ != P_TEST) return;
  Serial.println("[led] self-test stopped");
  idle();
}

void Indicator::showIfChanged() {
  const uint8_t* px = strip_.getPixels();
  size_t n = strip_.numPixels() * 3;
  if (shadowValid_ && memcmp(px, shadow_, n) == 0) return;
  memcpy(shadow_, px, n);
  shadowValid_ = true;
  if (muted_) return;
  if (LED_COUNT == 1) {
    // px 里是已经按亮度缩放过的 G、R、B
    rgbLedWrite(LED_PIN, px[1], px[0], px[2]);
#ifdef LED_PIN2
    rgbLedWrite(LED_PIN2, px[1], px[0], px[2]);
#endif
  } else {
    strip_.show();
  }
  if (LED_COUNT == 1) {
    // 单颗灯：按颜色归类（NEO_GRB：px[0]=G px[1]=R px[2]=B）
    uint8_t G = px[0], R = px[1], B = px[2];
    bool b = B > R && B > G;
    bool g = !b && G > R;
    bool y = !b && !g && R > 0 && (uint16_t)G * 3 >= R;
    bool r = !b && !g && !y && R > 0;
    uint8_t flags = (g ? 1 : 0) | (y ? 2 : 0) | (r ? 4 : 0) | (b ? 128 : 0) | (((uint8_t)pattern_ & 7) << 3);
    if (flags != lastFlags_) {
      lastFlags_ = flags;
      log_[logHead_] = Event{millis(), (uint8_t)pattern_, g, y, r, b};
      logHead_ = (logHead_ + 1) % LOG_N;
      if (logCount_ < LOG_N) ++logCount_;
    }
    return;
  }
  // 记录三组亮灭
  auto lit = [&](int from) { for (int i = from; i < from + 3 && i < LED_COUNT; ++i) if (px[i*3] || px[i*3+1] || px[i*3+2]) return true; return false; };
  // NEO_GRB：每颗 3 字节依次是 G、R、B。第 5 颗（下标 4）蓝分量最大 = 缺雨具的蓝灯
  bool b = LED_COUNT > 4 && px[4*3+2] > px[4*3] && px[4*3+2] > px[4*3+1];
  bool g = lit(0), y = lit(3) && !b, r = lit(6);
  uint8_t flags = (g ? 1 : 0) | (y ? 2 : 0) | (r ? 4 : 0) | (b ? 128 : 0) | (((uint8_t)pattern_ & 7) << 3);
  if (flags != lastFlags_) {
    lastFlags_ = flags;
    log_[logHead_] = Event{millis(), (uint8_t)pattern_, g, y, r, b};
    logHead_ = (logHead_ + 1) % LOG_N;
    if (logCount_ < LOG_N) ++logCount_;
  }
}

// 单颗板载灯：
//   待机 不亮；检查中 黄闪；登记 紫色呼吸
//   结果按 300ms 一格循环播放：都齐 [绿 绿]；只缺书 [红 灭]（红闪）；只缺日常物品 [红 绿]（红绿交替）；
//   书和日常物品都缺 [红 红]（红常亮）；缺雨具时在末尾加一格 [蓝]
void Indicator::renderSingle(uint32_t t) {
  const uint32_t YELLOW = strip_.Color(255, 140, 0);
  const uint32_t GREEN  = strip_.Color(0, 255, 40);
  const uint32_t RED    = strip_.Color(255, 0, 0);
  const uint32_t BLUE   = strip_.Color(0, 60, 255);
  uint32_t c = 0;
  switch (pattern_) {
    case P_OFF:   c = 0; break;            // 待机不亮（等待检测时不需要灯）
    case P_SPIN:  c = ((t / 250) % 2) ? 0 : YELLOW; break;
    case P_PULSE: {
      float ph = (t % 1600) / 1600.0f;
      float v = ph < 0.5f ? ph * 2 : (1 - ph) * 2;
      uint8_t b = (uint8_t)(20 + v * 200);
      c = strip_.Color(b / 2, 0, b);
      break;
    }
    case P_RESULT: {
      uint32_t seq[3]; int n = 2;
      if (!missBook_ && !missDaily_)      { seq[0] = GREEN; seq[1] = GREEN; }
      else if (missBook_ && !missDaily_)  { seq[0] = RED;   seq[1] = 0; }
      else if (!missBook_ && missDaily_)  { seq[0] = RED;   seq[1] = GREEN; }
      else                                { seq[0] = RED;   seq[1] = RED; }
      if (missRain_) seq[n++] = BLUE;
      c = seq[(t / 300) % n];
      break;
    }
    case P_DARK:  c = 0; break;
    case P_TEST: {
      static const uint32_t kColors[4] = {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFFFF};
      if (t < 4000) c = kColors[t / 1000];
      else { Serial.println("[led] self-test done"); pattern_ = P_OFF; c = 0; }
      break;
    }
  }
  strip_.setPixelColor(0, c);
  showIfChanged();
}

void Indicator::render() {
  uint32_t now = millis();
  uint32_t t = now - patternStart_;
  if (LED_COUNT == 1) { renderSingle(t); return; }
  // 灯位约定（9 颗，下标 0 起）：0~2 绿=装齐  3~5 黄=待机/检查中  6~8 红=缺东西
  const uint32_t YELLOW = strip_.Color(255, 140, 0);
  const uint32_t GREEN  = strip_.Color(0, 255, 40);
  const uint32_t RED    = strip_.Color(255, 0, 0);
  const uint32_t BLUE   = strip_.Color(0, 60, 255);
  auto group = [&](int from, uint32_t c) {  // 点亮 from 起的 3 颗（先清空）
    fill(0);
    for (int i = from; i < from + 3 && i < LED_COUNT; ++i) strip_.setPixelColor(i, c);
  };
  auto light = [&](int from, uint32_t c) {  // 点亮 from 起的 3 颗（不清空，用于叠加两组）
    for (int i = from; i < from + 3 && i < LED_COUNT; ++i) strip_.setPixelColor(i, c);
  };
  switch (pattern_) {
    case P_OFF:        // 待机：4~6 黄
      group(3, YELLOW);
      break;
    case P_SPIN:       // 检查中：4~6 黄色闪烁
      group(3, ((t / 250) % 2) ? YELLOW : 0);
      break;
    case P_PULSE: {    // 登记中：全部紫色呼吸
      float ph = (t % 1600) / 1600.0f;
      float v = ph < 0.5f ? ph * 2 : (1 - ph) * 2;
      uint8_t b = (uint8_t)(20 + v * 200);
      fill(strip_.Color(b / 2, 0, b));
      break;
    }
    case P_RESULT: {   // 1~3 绿 / 7~9 红；闪的那组指出缺的是哪一类
      bool on = (t % 600) < 300;
      fill(0);
      if (!missBook_ && !missDaily_) {          // 都齐：只亮绿
        light(0, GREEN);
      } else if (missBook_ && !missDaily_) {    // 只缺书：红闪 + 绿亮
        light(0, GREEN);
        if (on) light(6, RED);
      } else if (!missBook_ && missDaily_) {    // 只缺日常物品：绿闪 + 红亮
        light(6, RED);
        if (on) light(0, GREEN);
      } else {                                  // 书和日常物品都缺：只亮红
        light(6, RED);
      }
      if (missRain_ && on && LED_COUNT > 4) strip_.setPixelColor(4, BLUE);   // 缺雨具：第 5 颗蓝闪
      break;
    }
    case P_DARK:
      fill(0);
      break;
    case P_TEST: {
      static const uint32_t kColors[4] = {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFFFF};
      const uint32_t chaseStart = 4000, chaseEnd = chaseStart + (uint32_t)LED_COUNT * 150 + 600;
      if (t < chaseStart) {
        fill(kColors[t / 1000]);
      } else if (t < chaseEnd) {
        int lit = (int)((t - chaseStart) / 150) + 1;
        fill(0);
        for (int i = 0; i < LED_COUNT && i < lit; ++i) strip_.setPixelColor(i, strip_.Color(0, 120, 255));
      } else {
        Serial.println("[led] self-test done");
        pattern_ = P_OFF;
        group(3, YELLOW);
      }
      break;
    }
  }
  showIfChanged();
}

void Indicator::loop() {
  uint32_t now = millis();
  if (now - lastRender_ >= 30) {
    lastRender_ = now;
    render();
  }
}
