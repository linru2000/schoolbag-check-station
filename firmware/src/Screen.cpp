#include "Screen.h"
#include <math.h>
#include "ScreenMath.h"
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#define MU ((SemaphoreHandle_t)mu_)

// ---------- 画面签名（变了才重画） ----------
std::string ScreenView::signature() const {
  std::string s;
  s += (char)('0' + mode);
  s += timeStr; s += timeSynced ? 'T' : 't'; s += '|';
  s += targetLabel; s += '|';
  s += wxKnown ? 'W' : 'w'; s += wxFetching ? 'F' : 'f'; s += rain ? 'R' : 'r'; s += rainMode; s += ',';
  s += std::to_string(prob); s += ',';
  s += isnan(tmin) ? "x" : std::to_string((int)lroundf(tmin)); s += ',';
  s += isnan(tmax) ? "x" : std::to_string((int)lroundf(tmax)); s += '|';
  s += haveResult ? 'H' : 'h'; s += complete ? 'C' : 'c';
  for (const auto& m : missing) { s += m; s += ';'; }
  s += rainNeeded ? 'N' : 'n'; s += rainMissing ? 'M' : 'm';
  for (const auto& g : rainGear) { s += g; s += ';'; }
  s += std::to_string(requiredCount); s += ','; s += std::to_string(presentCount); s += ',';
  s += std::to_string(enrollCandidates); s += '|'; s += netHint;
  s += '|'; s += apSsid; s += apPass; s += apIp;
  return s;
}

#ifndef SCREEN_ENABLED
// ---------- 没有屏幕：空实现 ----------
void Screen::begin(int) {}
void Screen::setRotation(int) {}
void Screen::setBacklight(uint8_t pct) { backlight_ = pct; }
void Screen::show(const ScreenView& v) { view_ = v; }
void Screen::loop() {}
bool Screen::renderBandTo(uint16_t*, int) { return false; }
#else

// ---------- 硬件 ----------
class Screen::Device : public lgfx::LGFX_Device {
  lgfx::Panel_GC9A01 panel_;
  lgfx::Bus_SPI      bus_;
  lgfx::Light_PWM    light_;
 public:
  Device() {
    {
      auto cfg = bus_.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 20000000;   // 杜邦线飞线，不跑太快
      cfg.freq_read = 16000000;
      cfg.spi_3wire = true;      // 模块没有 MISO
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = TFT_SCLK;
      cfg.pin_mosi = TFT_MOSI;
      cfg.pin_miso = -1;
      cfg.pin_dc = TFT_DC;
      bus_.config(cfg);
      panel_.setBus(&bus_);
    }
    {
      auto cfg = panel_.config();
      cfg.pin_cs = TFT_CS;
      cfg.pin_rst = TFT_RST;
      cfg.pin_busy = -1;
      cfg.panel_width = 240;
      cfg.panel_height = 240;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.readable = false;
      cfg.invert = true;         // GC9A01 IPS 要反色
      cfg.rgb_order = false;
      cfg.dlen_16bit = false;
      cfg.bus_shared = false;
      panel_.config(cfg);
    }
    {
      auto cfg = light_.config();
      cfg.pin_bl = TFT_BL;
      cfg.invert = false;
      cfg.freq = 12000;
      cfg.pwm_channel = 7;       // 灯带用 RMT，不冲突
      light_.config(cfg);
      panel_.setLight(&light_);
    }
    setPanel(&panel_);
  }
};

// ---------- 颜色 / 字体 ----------
static const uint32_t C_BLACK  = 0x000000;
static const uint32_t C_WHITE  = 0xFFFFFF;
static const uint32_t C_GRAY   = 0xB4B2A9;
static const uint32_t C_DGRAY  = 0x444441;
static const uint32_t C_GREEN  = 0x97C459;
static const uint32_t C_GREEN2 = 0x639922;
static const uint32_t C_RED    = 0xF09595;
static const uint32_t C_RED2   = 0xE24B4A;
static const uint32_t C_BLUE   = 0x85B7EB;
static const uint32_t C_BLUE2  = 0x378ADD;
static const uint32_t C_YEL    = 0xFAC775;
static const uint32_t C_YEL2   = 0xEF9F27;
static const uint32_t C_PURP   = 0xAFA9EC;
static const uint32_t C_PURP2  = 0x7F77DD;

// 只带一套 16 号中文字库（每套约 350KB，多带几套 3MB 分区放不下）；标题用 2 倍放大
#define F16 (&fonts::efontCN_16)
#define FTIME (&fonts::FreeSansBold24pt7b)
static const float S1 = 1.0f, S2 = 2.0f;

static const int CX = 120, CY = 120;
static const int RING_R0 = 111, RING_R1 = 119;   // 圆环内外半径

// ---------- 生命周期 ----------
void Screen::begin(int rotation) {
  mu_ = xSemaphoreCreateMutex();
  dev_ = new Device();
  ok_ = dev_->init();
  if (!ok_) { Serial.println("[screen] 初始化失败（屏幕没接？）"); }
  dev_->setRotation(rotation & 3);
  dev_->fillScreen(C_BLACK);
  spr_ = new lgfx::LGFX_Sprite(dev_);
  spr_->setColorDepth(16);
  if (!spr_->createSprite(W, BAND_H)) {
    Serial.println("[screen] 分配条带缓冲失败");
    ok_ = false;
  }
  setBacklight(80);
  dirtyBand_ = 0;
  Serial.printf("[screen] GC9A01 %s，SCLK=%d MOSI=%d DC=%d CS=%d RST=%d BL=%d\n", ok_ ? "就绪" : "未就绪",
                TFT_SCLK, TFT_MOSI, TFT_DC, TFT_CS, TFT_RST, TFT_BL);
}

void Screen::setRotation(int r) {
  if (!dev_) return;
  dev_->setRotation(r & 3);
  dirtyBand_ = 0;
}

void Screen::setBacklight(uint8_t pct) {
  if (pct > 100) pct = 100;
  if (backlight_ == pct && dev_) return;
  backlight_ = pct;
  if (dev_) dev_->setBrightness((uint8_t)(pct * 255 / 100));
}

void Screen::show(const ScreenView& v) {
  if (!mu_) return;   // begin() 没调过（诊断时跳过屏幕）
  std::string sig = v.signature();
  if (sig == sig_) return;
  sig_ = sig;
  xSemaphoreTake(MU, portMAX_DELAY);
  view_ = v;
  xSemaphoreGive(MU);
  page_ = 0;
  pageMs_ = millis();
  dirtyBand_ = 0;
}

void Screen::loop() {
  if (!ok_) return;
  uint32_t now = millis();
  // 检查中：弧线转圈
  if (view_.mode == ScreenView::CHECKING && now - lastAnimMs_ >= 80 && dirtyBand_ >= BANDS) {
    lastAnimMs_ = now;
    spin_ = (spin_ + 12) % 360;
    dirtyBand_ = 0;
  }
  // 缺得多：每 3 秒翻一页
  if (view_.mode == ScreenView::RESULT) {
    int lines = (int)view_.missing.size() + (view_.rainMissing ? 1 : 0);
    int pages = (lines + 4) / 5;
    if (pages > 1 && now - pageMs_ >= 3000 && dirtyBand_ >= BANDS) {
      pageMs_ = now;
      page_ = (page_ + 1) % pages;
      dirtyBand_ = 0;
    }
  }
  if (dirtyBand_ < BANDS) {
    xSemaphoreTake(MU, portMAX_DELAY);
    if (dirtyBand_ == 0) { cur_.v = view_; cur_.spin = spin_; cur_.page = page_; }
    renderBand(*spr_, dirtyBand_, cur_);
    xSemaphoreGive(MU);
    spr_->pushSprite(dev_, 0, dirtyBand_ * BAND_H);
    ++dirtyBand_;
  }
}

bool Screen::renderBandTo(uint16_t* out, int band) {
  if (!ok_ || band < 0 || band >= BANDS) return false;
  xSemaphoreTake(MU, portMAX_DELAY);
  if (!shotSpr_) {
    shotSpr_ = new lgfx::LGFX_Sprite(dev_);
    shotSpr_->setColorDepth(16);
    if (!shotSpr_->createSprite(W, BAND_H)) { delete shotSpr_; shotSpr_ = nullptr; }
  }
  bool okRender = shotSpr_ != nullptr;
  if (okRender) {
    if (band == 0) { shot_.v = view_; shot_.spin = spin_; shot_.page = page_; }
    renderBand(*shotSpr_, band, shot_);
    for (int y = 0; y < BAND_H; ++y)
      for (int x = 0; x < W; ++x) out[y * W + x] = shotSpr_->readPixel(x, y);   // RGB565
  }
  xSemaphoreGive(MU);
  return okRender;
}

void Screen::renderBand(lgfx::LGFX_Sprite& spr, int band, const Frame& f) {
  spr.fillScreen(C_BLACK);
  drawFrame(spr, band * BAND_H, f);
}

// ---------- 绘图小工具 ----------
void Screen::drawText(lgfx::LovyanGFX& g, int oy, const char* s, int x, int y, const lgfx::IFont* font, uint32_t color, float size) {
  g.setFont(font);
  g.setTextSize(size);
  g.setTextDatum(textdatum_t::middle_center);
  g.setTextColor(color);
  g.drawString(s, x, y - oy);
}

// 圆内某一行可用的宽度（去掉圆环和边距）
static int usableWidth(int y) {
  float dy = (float)(y - CY);
  float r = RING_R0 - 6;
  if (fabsf(dy) >= r) return 0;
  return (int)(2 * sqrtf(r * r - dy * dy));
}

// 超宽就截断加"…"
static std::string fitText(lgfx::LovyanGFX& g, const lgfx::IFont* font, const std::string& s, int maxW) {
  g.setFont(font);
  g.setTextSize(1.0f);
  if (g.textWidth(s.c_str()) <= maxW) return s;
  std::string out = s;
  while (!out.empty()) {
    // 去掉最后一个 UTF-8 字符
    size_t n = out.size() - 1;
    while (n > 0 && (out[n] & 0xC0) == 0x80) --n;
    out.erase(n);
    if (g.textWidth((out + "…").c_str()) <= maxW) return out + "…";
  }
  return "…";
}

void Screen::drawRing(lgfx::LovyanGFX& g, int oy, uint32_t color) {
  g.fillArc(CX, CY - oy, RING_R0, RING_R1, 0, 360, color);
}

// 检查中：暗黄底 + 90° 亮弧转圈
void Screen::drawSpinnerRing(lgfx::LovyanGFX& g, int oy, int spin) {
  drawRing(g, oy, 0x4A3208);
  float a0 = spin - 90;   // LovyanGFX：0° 在 3 点钟方向，顺时针
  g.fillArc(CX, CY - oy, RING_R0, RING_R1, a0, a0 + 90, C_YEL2);
}

// 目标日温度环：顶部亮段按温差 1/3~1/2 圆周，蓝→红按温度上色，暗灰段同比例外推
void Screen::drawTempRing(lgfx::LovyanGFX& g, int oy, const ScreenView& v) {
  using namespace screenmath;
  if (isnan(v.tmin) || isnan(v.tmax)) { drawRing(g, oy, C_DGRAY); return; }
  float tmin = v.tmin, tmax = v.tmax;
  if (tmax < tmin) { float t = tmin; tmin = tmax; tmax = t; }
  float lit = litArcDeg(tmax - tmin);
  const int STEP = 2;
  for (int a = -180; a < 180; a += STEP) {
    float mid = a + STEP / 2.0f;
    RGB c = tempColor(tempAtAngle(mid, tmin, tmax, lit));
    if (!inLitArc(mid, lit)) c = dim(c, 0.22f);
    uint32_t col = ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | c.b;
    g.fillArc(CX, CY - oy, RING_R0, RING_R1, a - 90 - 0.5f, a + STEP - 90 + 0.5f, col);
  }
  // 亮段两端：内圈度数 + 指向环的小三角
  auto mark = [&](float angDeg, float temp) {
    float rad = angDeg * (float)M_PI / 180.0f;
    float sx = sinf(rad), cy = -cosf(rad);
    int tx = CX + (int)lroundf(80 * sx), ty = CY + (int)lroundf(80 * cy);
    char buf[12];
    snprintf(buf, sizeof(buf), "%d°", (int)lroundf(temp));
    drawText(g, oy, buf, tx, ty, F16, C_WHITE);
    // 三角：尖端朝外，在半径 104 处；底边在半径 96
    float px = -cy, py = sx;   // 垂直方向
    int x0 = CX + (int)lroundf(105 * sx), y0 = CY + (int)lroundf(105 * cy);
    int x1 = CX + (int)lroundf(96 * sx + 4 * px), y1 = CY + (int)lroundf(96 * cy + 4 * py);
    int x2 = CX + (int)lroundf(96 * sx - 4 * px), y2 = CY + (int)lroundf(96 * cy - 4 * py);
    g.fillTriangle(x0, y0 - oy, x1, y1 - oy, x2, y2 - oy, C_WHITE);
  };
  mark(-lit / 2, tmin);
  mark(+lit / 2, tmax);
}

// 天气一行："有雨 92% · 带雨具" 蓝 / "不下雨 5%" 黄 / "预报未取到" 灰
void Screen::drawWeatherLine(lgfx::LovyanGFX& g, int oy, int y, const ScreenView& v) {
  char buf[48];
  uint32_t col = C_GRAY;
  if (v.rainMode == "off") { snprintf(buf, sizeof(buf), "不检查雨具"); }
  else if (v.rainMode == "on") { snprintf(buf, sizeof(buf), "按下雨天检查"); col = C_BLUE; }
  else if (!v.wxKnown) { snprintf(buf, sizeof(buf), v.wxFetching ? "天气预报获取中" : "天气预报未取到"); }
  else if (v.rain) {
    if (v.prob >= 0) snprintf(buf, sizeof(buf), "有雨 %d%% · 带雨具", v.prob);
    else snprintf(buf, sizeof(buf), "有雨 · 带雨具");
    col = C_BLUE;
  } else {
    if (v.prob >= 0) snprintf(buf, sizeof(buf), "不下雨 %d%%", v.prob);
    else snprintf(buf, sizeof(buf), "不下雨");
    col = C_YEL;
  }
  drawText(g, oy, buf, CX, y, F16, col);
}

// ---------- 整幅画面 ----------
void Screen::drawFrame(lgfx::LovyanGFX& g, int oy, const Frame& f) {
  const ScreenView& v = f.v;
  switch (v.mode) {
    case ScreenView::IDLE: {
      drawTempRing(g, oy, v);
      drawText(g, oy, v.targetLabel.c_str(), CX, 54, F16, C_GRAY);
      drawText(g, oy, v.timeSynced ? v.timeStr : "--:--", CX, 112, FTIME, C_WHITE);
      if (!v.apSsid.empty()) {
        // 热点模式：告诉用户怎么连上来设置 Wi-Fi
        drawText(g, oy, (std::string("连热点 ") + v.apSsid).c_str(), CX, 152, F16, C_YEL);
        drawText(g, oy, (std::string("密码 ") + v.apPass).c_str(), CX, 174, F16, C_WHITE);
        drawText(g, oy, (std::string("打开 ") + v.apIp).c_str(), CX, 196, F16, C_GRAY);
      } else {
        drawWeatherLine(g, oy, 156, v);
        drawText(g, oy, "背着书包走过来", CX, 184, F16, C_GRAY);
        if (!v.netHint.empty()) drawText(g, oy, fitText(g, F16, v.netHint, usableWidth(206)).c_str(), CX, 206, F16, C_GRAY);
      }
      break;
    }
    case ScreenView::CHECKING: {
      drawSpinnerRing(g, oy, f.spin);
      drawText(g, oy, "正在检查", CX, 110, F16, C_WHITE, S2);
      drawText(g, oy, "请稍等", CX, 150, F16, C_GRAY);
      break;
    }
    case ScreenView::ENROLL: {
      drawRing(g, oy, C_PURP2);
      drawText(g, oy, "登记中", CX, 104, F16, C_PURP, S2);
      char buf[32];
      snprintf(buf, sizeof(buf), "读到 %d 个新标签", v.enrollCandidates);
      drawText(g, oy, buf, CX, 142, F16, C_WHITE);
      drawText(g, oy, "去手机上起名字", CX, 168, F16, C_GRAY);
      break;
    }
    case ScreenView::RESULT: {
      int lines = (int)v.missing.size() + (v.rainMissing ? 1 : 0);
      if (!v.haveResult || v.complete) {
        drawRing(g, oy, C_GREEN2);
        // 对勾
        g.drawWideLine(96, 72 - oy, 112, 88 - oy, 5, C_GREEN);
        g.drawWideLine(112, 88 - oy, 146, 54 - oy, 5, C_GREEN);
        drawText(g, oy, "装齐了", CX, 120, F16, C_GREEN, S2);
        char buf[40];
        snprintf(buf, sizeof(buf), "%d 件都在包里", v.presentCount);
        drawText(g, oy, buf, CX, 154, F16, C_WHITE);
        drawWeatherLine(g, oy, 184, v);
      } else if (v.missing.empty() && v.rainMissing) {
        drawRing(g, oy, C_BLUE2);
        drawText(g, oy, "还缺雨具", CX, 96, F16, C_BLUE, S2);
        char buf[40];
        if (v.prob >= 0) snprintf(buf, sizeof(buf), "有雨 %d%%", v.prob); else snprintf(buf, sizeof(buf), "预报有雨");
        drawText(g, oy, buf, CX, 134, F16, C_WHITE);
        std::string gear;
        for (size_t i = 0; i < v.rainGear.size() && i < 3; ++i) { if (i) gear += "、"; gear += v.rainGear[i]; }
        gear += " 任带一件";
        drawText(g, oy, fitText(g, F16, gear, usableWidth(164)).c_str(), CX, 164, F16, C_GRAY);
      } else {
        drawRing(g, oy, C_RED2);
        char buf[32];
        snprintf(buf, sizeof(buf), "还缺 %d 项", lines);
        drawText(g, oy, buf, CX, 56, F16, C_RED, S2);
        int pages = (lines + 4) / 5;
        int from = f.page * 5;
        for (int i = from, row = 0; i < lines && row < 5; ++i, ++row) {
          int y = 92 + row * 24;
          if (i < (int)v.missing.size()) {
            drawText(g, oy, fitText(g, F16, v.missing[i], usableWidth(y)).c_str(), CX, y, F16, C_WHITE);
          } else {
            drawText(g, oy, "雨具（有雨）", CX, y, F16, C_BLUE);
          }
        }
        if (pages > 1) {
          snprintf(buf, sizeof(buf), "%d / %d", f.page + 1, pages);
          drawText(g, oy, buf, CX, 214, F16, C_GRAY);
        } else {
          drawText(g, oy, v.targetLabel.c_str(), CX, 214, F16, C_GRAY);
        }
      }
      break;
    }
  }
}
#endif
