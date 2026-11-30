#include <unity.h>
#include "BagCheck.h"

using namespace bag;

static Timetable makeTT() {
  Timetable tt;
  tt.subjects = {"语文", "数学", "英语", "科学", "体育", "美术"};
  tt.days["mon"] = {"语文", "数学", "英语"};
  tt.days["tue"] = {"语文", "数学", "科学"};
  tt.days["wed"] = {"语文", "英语", "体育"};
  tt.days["thu"] = {"数学", "英语", "美术"};
  tt.days["fri"] = {"语文", "数学", "体育"};
  return tt;
}

static std::vector<Book> makeBooks() {
  return {
    {"E2000000000000000000AA01", "语文课本", "语文"},
    {"E2000000000000000000AA02", "语文练习册", "语文"},
    {"E2000000000000000000AA03", "数学课本", "数学"},
    {"E2000000000000000000AA04", "英语课本", "英语"},
    {"E2000000000000000000AA05", "科学课本", "科学"},
    {"E2000000000000000000AA06", "美术用品", "美术"},
    {"E2000000000000000000BB01", "水杯", "物品", "daily"},
    {"E2000000000000000000BB02", "餐具", "物品", "daily"},
    {"E2000000000000000000CC01", "书包", "书包", "bag"},
  };
}
static const char* kBag = "E2000000000000000000CC01";

// 2026-10-29 是周四
static DateTime thu(int hour) { DateTime d; d.year = 2026; d.month = 10; d.day = 29; d.hour = hour; d.weekday = 4; return d; }

void test_weekday_helpers() {
  TEST_ASSERT_EQUAL_STRING("mon", weekdayKey(1));
  TEST_ASSERT_EQUAL_STRING("周四", weekdayCn(4));
  TEST_ASSERT_EQUAL(5, weekdayIndex("fri"));
  TEST_ASSERT_EQUAL(-1, weekdayIndex("xyz"));
  TEST_ASSERT_EQUAL_STRING("2026-10-29", formatDate(2026, 10, 29).c_str());
  DateTime d = thu(19); d.minute = 2; d.second = 11;
  TEST_ASSERT_EQUAL_STRING("2026-10-29T19:02:11", formatDateTime(d).c_str());
}

void test_add_days_month_and_leap_rollover() {
  DateTime d; d.year = 2026; d.month = 10; d.day = 31; d.weekday = 6;  // 周六
  DateTime n = addDays(d, 1);
  TEST_ASSERT_EQUAL(11, n.month); TEST_ASSERT_EQUAL(1, n.day); TEST_ASSERT_EQUAL(0, n.weekday);
  DateTime e; e.year = 2028; e.month = 2; e.day = 28; e.weekday = 1;
  TEST_ASSERT_EQUAL(29, addDays(e, 1).day);
  DateTime y; y.year = 2026; y.month = 12; y.day = 31; y.weekday = 4;
  DateTime ny = addDays(y, 1);
  TEST_ASSERT_EQUAL(2027, ny.year); TEST_ASSERT_EQUAL(1, ny.month); TEST_ASSERT_EQUAL(1, ny.day);
}

void test_target_before_cutoff_is_today() {
  Target t = computeTarget(thu(7), 18, makeTT());
  TEST_ASSERT_EQUAL(0, t.daysAhead);
  TEST_ASSERT_EQUAL_STRING("2026-10-29", t.date.c_str());
  TEST_ASSERT_EQUAL_STRING("thu", t.weekday.c_str());
  TEST_ASSERT_EQUAL_STRING("今天 · 周四", t.label.c_str());
}

void test_target_after_cutoff_is_tomorrow() {
  Target t = computeTarget(thu(19), 18, makeTT());
  TEST_ASSERT_EQUAL(1, t.daysAhead);
  TEST_ASSERT_EQUAL_STRING("fri", t.weekday.c_str());
  TEST_ASSERT_EQUAL_STRING("明天 · 周五", t.label.c_str());
}

void test_target_skips_weekend() {
  DateTime fri = thu(20); fri.day = 30; fri.weekday = 5;
  Target t = computeTarget(fri, 18, makeTT());
  TEST_ASSERT_EQUAL(3, t.daysAhead);
  TEST_ASSERT_EQUAL_STRING("2026-11-02", t.date.c_str());
  TEST_ASSERT_EQUAL_STRING("mon", t.weekday.c_str());
  TEST_ASSERT_EQUAL_STRING("11月2日 · 周一", t.label.c_str());

  DateTime sat = thu(9); sat.day = 31; sat.weekday = 6;
  Target s = computeTarget(sat, 18, makeTT());
  TEST_ASSERT_EQUAL_STRING("mon", s.weekday.c_str());
  TEST_ASSERT_EQUAL(2, s.daysAhead);
  TEST_ASSERT_EQUAL_STRING("后天 · 周一", s.label.c_str());
}

// 周末补课：临时调整里给周六加了书，周六就按上学日检查；周五晚上也指向周六而不是周一
void test_override_add_books_makes_weekend_a_school_day() {
  Overrides ov;
  ov["2026-10-31"].addBooks = {"E2000000000000000000AA01", "E2000000000000000000AA03"};
  DateTime fri = thu(20); fri.day = 30; fri.weekday = 5;
  Target t = computeTarget(fri, 18, makeTT(), &ov);
  TEST_ASSERT_EQUAL_STRING("2026-10-31", t.date.c_str());
  TEST_ASSERT_EQUAL_STRING("明天 · 周六", t.label.c_str());

  DateTime sat = thu(9); sat.day = 31; sat.weekday = 6;
  CheckResult r = check(makeBooks(), makeTT(), ov, sat, 18, {});
  TEST_ASSERT_EQUAL_STRING("今天 · 周六", r.target.label.c_str());
  TEST_ASSERT_EQUAL(0, r.subjects.size());          // 课表周六没课
  TEST_ASSERT_EQUAL(4, r.required.size());          // 语文课本 + 数学课本 + 两件每日物品
  TEST_ASSERT_EQUAL(4, r.missing.size());

  // 周六过了 cutoff → 下一个上学日还是周一
  DateTime satNight = sat; satNight.hour = 20;
  Target n = computeTarget(satNight, 18, makeTT(), &ov);
  TEST_ASSERT_EQUAL_STRING("mon", n.weekday.c_str());

  // 只写"不上某科"不算补课：周六仍然跳过
  Overrides rmOnly;
  rmOnly["2026-10-31"].removeSubjects = {"体育"};
  Target k = computeTarget(sat, 18, makeTT(), &rmOnly);
  TEST_ASSERT_EQUAL_STRING("mon", k.weekday.c_str());
}

// 雨具：有雨时至少带一件；不下雨不要求，带了也不算多带；没登记雨具则不要求
void test_rain_gear_required_only_when_rain_expected() {
  std::vector<Book> books = makeBooks();
  books.push_back({"E2000000000000000000DD01", "雨伞", "雨具", "rain"});
  books.push_back({"E2000000000000000000DD02", "雨衣", "雨具", "rain"});
  // 周四 7 点：数学、英语、美术 + 两件每日物品，全带了
  std::set<std::string> full = {"E2000000000000000000AA03", "E2000000000000000000AA04", "E2000000000000000000AA06",
                                "E2000000000000000000BB01", "E2000000000000000000BB02", kBag};

  CheckResult dry = check(books, makeTT(), {}, thu(7), 18, full, false);
  TEST_ASSERT_TRUE(dry.complete());
  TEST_ASSERT_FALSE(dry.rainNeeded);
  TEST_ASSERT_EQUAL(2, dry.rainGear.size());

  CheckResult wet = check(books, makeTT(), {}, thu(7), 18, full, true);
  TEST_ASSERT_TRUE(wet.rainNeeded);
  TEST_ASSERT_TRUE(wet.rainMissing);
  TEST_ASSERT_FALSE(wet.complete());
  TEST_ASSERT_EQUAL(0, wet.missing.size());   // 书和每日物品不缺，只缺雨具
  TEST_ASSERT_EQUAL(1, wet.todo());

  std::set<std::string> withCoat = full; withCoat.insert("E2000000000000000000DD02");
  CheckResult ok = check(books, makeTT(), {}, thu(7), 18, withCoat, true);
  TEST_ASSERT_FALSE(ok.rainMissing);          // 任带一件即可
  TEST_ASSERT_TRUE(ok.complete());
  TEST_ASSERT_EQUAL(0, ok.extra.size());

  CheckResult sunnyUmbrella = check(books, makeTT(), {}, thu(7), 18, withCoat, false);
  TEST_ASSERT_TRUE(sunnyUmbrella.complete());
  TEST_ASSERT_EQUAL(0, sunnyUmbrella.extra.size());   // 晴天带伞不算多带

  CheckResult noGear = check(makeBooks(), makeTT(), {}, thu(7), 18, full, true);
  TEST_ASSERT_TRUE(noGear.rainExpected);
  TEST_ASSERT_FALSE(noGear.rainNeeded);       // 没登记雨具，没法检查，不拦
  TEST_ASSERT_TRUE(noGear.complete());
  TEST_ASSERT_TRUE(isValidKind("rain"));
}

void test_empty_timetable_falls_back_to_weekdays() {
  Timetable tt;
  DateTime sat = thu(9); sat.day = 31; sat.weekday = 6;
  Target t = computeTarget(sat, 18, tt);
  TEST_ASSERT_EQUAL_STRING("mon", t.weekday.c_str());
  Target w = computeTarget(thu(9), 18, tt);
  TEST_ASSERT_EQUAL(0, w.daysAhead);
}

void test_check_complete_with_extra_and_unknown() {
  // 周四：数学、英语、美术 → 数学课本、英语课本、美术用品
  std::set<std::string> present = {
    "E2000000000000000000AA03", "E2000000000000000000AA04", "E2000000000000000000AA06",
    "E2000000000000000000AA05",  // 科学课本：多带
    "E2FFFFFFFFFFFFFFFFFFFFFF",  // 未登记
  };
  CheckResult r = check(makeBooks(), makeTT(), {}, thu(7), 18, present);
  TEST_ASSERT_FALSE(r.complete());               // 水杯、餐具没带
  TEST_ASSERT_EQUAL(3, r.subjects.size());
  TEST_ASSERT_EQUAL(5, r.required.size());       // 3 本书 + 2 件每日物品
  TEST_ASSERT_EQUAL_STRING("数学课本", r.required[0].book.name.c_str());
  TEST_ASSERT_EQUAL_STRING("水杯", r.required[3].book.name.c_str());
  TEST_ASSERT_EQUAL(2, r.missing.size());
  TEST_ASSERT_TRUE(r.required[0].present);
  TEST_ASSERT_EQUAL(1, r.extra.size());
  TEST_ASSERT_EQUAL_STRING("科学课本", r.extra[0].name.c_str());
  TEST_ASSERT_EQUAL(1, r.unknown.size());
  TEST_ASSERT_EQUAL_STRING("E2FFFFFFFFFFFFFFFFFFFFFF", r.unknown[0].c_str());
}

void test_check_missing_lists_each_book_of_subject() {
  // 周四 19 点 → 周五：语文、数学、体育 → 语文课本、语文练习册、数学课本（体育没有书）
  std::set<std::string> present = {"E2000000000000000000AA01"};
  CheckResult r = check(makeBooks(), makeTT(), {}, thu(19), 18, present);
  TEST_ASSERT_FALSE(r.complete());
  TEST_ASSERT_EQUAL(5, r.required.size());
  TEST_ASSERT_EQUAL(4, r.missing.size());
  TEST_ASSERT_EQUAL_STRING("语文练习册", r.missing[0].name.c_str());
  TEST_ASSERT_EQUAL_STRING("数学课本", r.missing[1].name.c_str());
  TEST_ASSERT_EQUAL_STRING("水杯", r.missing[2].name.c_str());
  TEST_ASSERT_EQUAL(0, r.extra.size());
}

void test_overrides_remove_subject_and_add_book() {
  Overrides ov;
  ov["2026-10-30"].removeSubjects = {"数学"};
  ov["2026-10-30"].addBooks = {"E2000000000000000000AA06", "E2DEADBEEF00000000000000"};  // 美术用品 + 一个不存在的
  std::set<std::string> present = {"E2000000000000000000AA01", "E2000000000000000000AA02", "E2000000000000000000AA06",
                                   "E2000000000000000000BB01", "E2000000000000000000BB02"};
  CheckResult r = check(makeBooks(), makeTT(), ov, thu(19), 18, present);
  TEST_ASSERT_EQUAL(2, r.subjects.size());  // 语文、体育
  TEST_ASSERT_EQUAL(5, r.required.size());  // 语文课本、语文练习册、水杯、餐具、美术用品
  TEST_ASSERT_EQUAL_STRING("美术用品", r.required[4].book.name.c_str());
  TEST_ASSERT_TRUE(r.complete());
  TEST_ASSERT_EQUAL(0, r.extra.size());
}

void test_duplicate_subject_in_timetable_counted_once() {
  Timetable tt = makeTT();
  tt.days["thu"] = {"数学", "数学", "英语"};
  CheckResult r = check(makeBooks(), tt, {}, thu(7), 18, {});
  TEST_ASSERT_EQUAL(2, r.subjects.size());
  TEST_ASSERT_EQUAL(4, r.required.size());   // 2 本书 + 2 件物品
  TEST_ASSERT_EQUAL(4, r.missing.size());
}

void test_bag_tag_is_ignored_in_compare_and_listed_by_helper() {
  std::set<std::string> bags = bagEpcs(makeBooks());
  TEST_ASSERT_EQUAL(1, bags.size());
  TEST_ASSERT_TRUE(bags.count(kBag) > 0);
  TEST_ASSERT_TRUE(isValidKind("daily"));
  TEST_ASSERT_FALSE(isValidKind("stuff"));

  // 书包标签在包内：不算多带、不算未知、不进 required
  std::set<std::string> present = {kBag, "E2000000000000000000AA03", "E2000000000000000000AA04",
                                   "E2000000000000000000AA06", "E2000000000000000000BB01", "E2000000000000000000BB02"};
  CheckResult r = check(makeBooks(), makeTT(), {}, thu(7), 18, present);
  TEST_ASSERT_TRUE(r.complete());
  TEST_ASSERT_EQUAL(0, r.extra.size());
  TEST_ASSERT_EQUAL(0, r.unknown.size());
  for (const auto& bs : r.required) TEST_ASSERT_TRUE(bs.book.kind != "bag");

  // override 里试图追加书包标签：忽略
  Overrides ov;
  ov["2026-10-29"].addBooks = {kBag};
  CheckResult r2 = check(makeBooks(), makeTT(), ov, thu(7), 18, present);
  TEST_ASSERT_EQUAL(5, r2.required.size());
}

void test_daily_items_required_even_when_no_subjects() {
  Timetable tt = makeTT();
  tt.days["thu"] = {"体育"};  // 体育没有书
  CheckResult r = check(makeBooks(), tt, {}, thu(7), 18, {"E2000000000000000000BB01"});
  TEST_ASSERT_EQUAL(2, r.required.size());
  TEST_ASSERT_EQUAL(1, r.missing.size());
  TEST_ASSERT_EQUAL_STRING("餐具", r.missing[0].name.c_str());
  TEST_ASSERT_EQUAL_STRING("daily", r.missing[0].kind.c_str());
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_weekday_helpers);
  RUN_TEST(test_add_days_month_and_leap_rollover);
  RUN_TEST(test_target_before_cutoff_is_today);
  RUN_TEST(test_target_after_cutoff_is_tomorrow);
  RUN_TEST(test_target_skips_weekend);
  RUN_TEST(test_override_add_books_makes_weekend_a_school_day);
  RUN_TEST(test_rain_gear_required_only_when_rain_expected);
  RUN_TEST(test_empty_timetable_falls_back_to_weekdays);
  RUN_TEST(test_check_complete_with_extra_and_unknown);
  RUN_TEST(test_check_missing_lists_each_book_of_subject);
  RUN_TEST(test_overrides_remove_subject_and_add_book);
  RUN_TEST(test_duplicate_subject_in_timetable_counted_once);
  RUN_TEST(test_bag_tag_is_ignored_in_compare_and_listed_by_helper);
  RUN_TEST(test_daily_items_required_even_when_no_subjects);
  return UNITY_END();
}
