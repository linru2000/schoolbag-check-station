#include <unity.h>
#include "ScreenMath.h"

using namespace screenmath;

void setUp() {}
void tearDown() {}

void test_temp_color_clamps_to_blue_and_red() {
  RGB cold = tempColor(-12), zero = tempColor(0), hot = tempColor(55), forty = tempColor(40);
  TEST_ASSERT_EQUAL_UINT8(zero.r, cold.r); TEST_ASSERT_EQUAL_UINT8(zero.g, cold.g); TEST_ASSERT_EQUAL_UINT8(zero.b, cold.b);
  TEST_ASSERT_EQUAL_UINT8(0x37, zero.r); TEST_ASSERT_EQUAL_UINT8(0xDD, zero.b);   // 蓝
  TEST_ASSERT_EQUAL_UINT8(forty.r, hot.r); TEST_ASSERT_EQUAL_UINT8(forty.b, hot.b);
  TEST_ASSERT_EQUAL_UINT8(0xE2, forty.r); TEST_ASSERT_EQUAL_UINT8(0x4A, forty.b); // 红
  RGB nan = tempColor(NAN);
  TEST_ASSERT_EQUAL_UINT8(zero.r, nan.r);
}

void test_temp_color_interpolates_between_stops() {
  RGB mid = tempColor(5);   // 蓝(0x37,0x8A,0xDD) 与 青(0x5D,0xCA,0xA5) 中点
  TEST_ASSERT_EQUAL_UINT8((0x37 + 0x5D) / 2, mid.r);
  TEST_ASSERT_EQUAL_UINT8((0x8A + 0xCA) / 2, mid.g);
  TEST_ASSERT_EQUAL_UINT8((0xDD + 0xA5) / 2, mid.b);
  RGB t20 = tempColor(20);
  TEST_ASSERT_EQUAL_UINT8(0x97, t20.r); TEST_ASSERT_EQUAL_UINT8(0xC4, t20.g); TEST_ASSERT_EQUAL_UINT8(0x59, t20.b);
}

void test_lit_arc_between_third_and_half() {
  TEST_ASSERT_FLOAT_WITHIN(0.01, 120, litArcDeg(0));
  TEST_ASSERT_FLOAT_WITHIN(0.01, 150, litArcDeg(7.5));
  TEST_ASSERT_FLOAT_WITHIN(0.01, 180, litArcDeg(15));
  TEST_ASSERT_FLOAT_WITHIN(0.01, 180, litArcDeg(30));
  TEST_ASSERT_FLOAT_WITHIN(0.01, 120, litArcDeg(-3));
  TEST_ASSERT_FLOAT_WITHIN(0.01, 120, litArcDeg(NAN));
}

void test_temp_at_angle_maps_lit_arc_and_extrapolates() {
  float lit = litArcDeg(9);   // 156°
  TEST_ASSERT_FLOAT_WITHIN(0.01, 9,  tempAtAngle(-lit / 2, 9, 18, lit));
  TEST_ASSERT_FLOAT_WITHIN(0.01, 18, tempAtAngle(+lit / 2, 9, 18, lit));
  TEST_ASSERT_FLOAT_WITHIN(0.01, 13.5, tempAtAngle(0, 9, 18, lit));
  TEST_ASSERT_TRUE(tempAtAngle(-180, 9, 18, lit) < 9);     // 底部外推更冷
  TEST_ASSERT_TRUE(tempAtAngle(180, 9, 18, lit) > 18);     // 另一侧更热
  TEST_ASSERT_TRUE(inLitArc(0, lit));
  TEST_ASSERT_TRUE(inLitArc(-78, lit));
  TEST_ASSERT_FALSE(inLitArc(-79, lit));
  TEST_ASSERT_FALSE(inLitArc(170, lit));
}

void test_dim_scales_each_channel() {
  RGB d = dim({200, 100, 50}, 0.2f);
  TEST_ASSERT_EQUAL_UINT8(40, d.r); TEST_ASSERT_EQUAL_UINT8(20, d.g); TEST_ASSERT_EQUAL_UINT8(10, d.b);
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_temp_color_clamps_to_blue_and_red);
  RUN_TEST(test_temp_color_interpolates_between_stops);
  RUN_TEST(test_lit_arc_between_third_and_half);
  RUN_TEST(test_temp_at_angle_maps_lit_arc_and_extrapolates);
  RUN_TEST(test_dim_scales_each_channel);
  return UNITY_END();
}
