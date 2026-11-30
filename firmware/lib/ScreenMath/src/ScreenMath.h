// ScreenMath — 圆屏温度环的纯计算，不依赖 Arduino，native 测试覆盖。
//
// 圆环 = 目标日温度环：顶部一段点亮，长度按温差定（温差 0℃ 占圆周 1/3，≥15℃ 占 1/2），
// 亮段起点是最低温的颜色、终点是最高温的颜色，暗灰段沿同一比例向两头外推渐变。
// 颜色标尺：0℃ 蓝 → 10℃ 青 → 20℃ 绿 → 27℃ 黄 → 33℃ 橙 → 40℃ 红（≤0 全蓝，≥40 全红）。
#pragma once
#include <cstdint>
#include <cmath>

namespace screenmath {

struct RGB { uint8_t r, g, b; };

// 温度 → 颜色（线性插值）
inline RGB tempColor(float t) {
  struct Stop { float t; RGB c; };
  static const Stop k[] = {
    {0,  {0x37, 0x8A, 0xDD}},   // 蓝
    {10, {0x5D, 0xCA, 0xA5}},   // 青
    {20, {0x97, 0xC4, 0x59}},   // 绿
    {27, {0xFA, 0xC7, 0x75}},   // 黄
    {33, {0xEF, 0x9F, 0x27}},   // 橙
    {40, {0xE2, 0x4B, 0x4A}},   // 红
  };
  const int n = sizeof(k) / sizeof(k[0]);
  if (std::isnan(t) || t <= k[0].t) return k[0].c;
  if (t >= k[n - 1].t) return k[n - 1].c;
  for (int i = 1; i < n; ++i) {
    if (t <= k[i].t) {
      float f = (t - k[i - 1].t) / (k[i].t - k[i - 1].t);
      auto mix = [&](uint8_t a, uint8_t b) { return (uint8_t)(a + (b - a) * f + 0.5f); };
      return {mix(k[i - 1].c.r, k[i].c.r), mix(k[i - 1].c.g, k[i].c.g), mix(k[i - 1].c.b, k[i].c.b)};
    }
  }
  return k[n - 1].c;
}

// 亮段长度（度）：温差 0 → 120°（1/3 圆周），≥15 → 180°（1/2 圆周）
inline float litArcDeg(float spread) {
  if (std::isnan(spread) || spread < 0) spread = 0;
  if (spread > 15) spread = 15;
  return 120.0f + spread * 4.0f;
}

// 圆环上某个角度（相对正上方，顺时针为正，-180..180）对应的温度：
// 亮段 [-lit/2, +lit/2] 线性映射到 tmin..tmax，亮段外按同比例外推
inline float tempAtAngle(float angleFromTop, float tmin, float tmax, float litDeg) {
  float half = litDeg / 2;
  float f = (angleFromTop + half) / litDeg;   // 0 = 亮段起点，1 = 终点
  return tmin + (tmax - tmin) * f;
}

inline bool inLitArc(float angleFromTop, float litDeg) {
  return angleFromTop >= -litDeg / 2 && angleFromTop <= litDeg / 2;
}

// 暗灰段：颜色乘 k
inline RGB dim(RGB c, float k) {
  return {(uint8_t)(c.r * k), (uint8_t)(c.g * k), (uint8_t)(c.b * k)};
}

}  // namespace screenmath
