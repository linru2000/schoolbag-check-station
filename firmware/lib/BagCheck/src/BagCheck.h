// BagCheck — 课表比对逻辑：目标日 → 需要带的书 → 与包内标签比对。
// 纯 C++17（std::string / vector / map / set），不依赖 Arduino，可在 Mac 上测试。
#pragma once
#include <string>
#include <vector>
#include <map>
#include <set>

namespace bag {

// kind: "book" 按课表科目决定是否要带；"daily" 每个上学日都要带（水杯、餐具）；
//       "rain" 雨具（雨伞、雨衣）：目标日预报有雨时至少带一件，不下雨时带不带都不提示；
//       "bag" 书包本身的标签，放上垫子即触发检查，不参与缺/多比对
struct Book {
  std::string epc;      // 大写十六进制，无空格
  std::string name;     // 语文课本
  std::string subject;  // 语文（daily 可填"物品"，bag 可填"书包"）
  std::string kind = "book";
};

bool isValidKind(const std::string& kind);
std::set<std::string> bagEpcs(const std::vector<Book>& books);

struct Timetable {
  std::vector<std::string> subjects;                        // 全部科目（供界面选择）
  std::map<std::string, std::vector<std::string>> days;     // "mon".."sun" → 科目列表
  // 该星期几是否上学：有课表条目即上学；全周都没有条目时退化为周一~周五
  bool isSchoolDay(const std::string& wd) const;
  const std::vector<std::string>& subjectsOn(const std::string& wd) const;
};

struct Override {
  std::vector<std::string> addBooks;        // 额外要带的书（EPC）
  std::vector<std::string> removeSubjects;  // 这天不上的科目
};
using Overrides = std::map<std::string, Override>;  // "YYYY-MM-DD" → 调整

struct DateTime {
  int year = 2026, month = 1, day = 1;
  int hour = 0, minute = 0, second = 0;
  int weekday = 4;  // 0=周日 … 6=周六（与 C tm_wday 一致）
};

struct Target {
  std::string date;     // "2026-10-29"
  std::string weekday;  // "thu"
  std::string label;    // "明天 · 周四"
  int daysAhead = 0;    // 0 今天 1 明天 …
};

// 日期工具
const char* weekdayKey(int wday);          // 0..6 → "sun".."sat"
const char* weekdayCn(int wday);           // 0..6 → "周日".."周六"
std::string formatDate(int y, int m, int d);
std::string formatDateTime(const DateTime& dt);  // "2026-10-28T19:02:11"
DateTime addDays(const DateTime& dt, int n);
int weekdayIndex(const std::string& key);  // "mon" → 1，未知 → -1

// 目标日：now.hour < cutoffHour 且今天上学 → 今天；否则下一个上学日（最多向后找 7 天）。
// 上学日 = 课表里有课的星期几，或者临时调整里给那天加了要带的书（周末补课）。
Target computeTarget(const DateTime& now, int cutoffHour, const Timetable& tt, const Overrides* ov = nullptr);

struct BookStatus {
  Book book;
  bool present = false;
};

struct CheckResult {
  Target target;
  std::vector<std::string> subjects;   // 目标日科目（已扣除 override 删除项）
  std::vector<BookStatus> required;    // 需要带的书和物品及是否在包内（先科目书、再每日物品、再临时追加）
  std::vector<Book> missing;           // 需要但没在包里
  std::vector<Book> extra;             // 已登记、在包里、但今天不需要
  std::vector<std::string> unknown;    // 在包里但未登记的 EPC
  // 雨具：目标日预报有雨(rainExpected)且登记过雨具 → rainNeeded；一件都没在包里 → rainMissing
  bool rainExpected = false;
  bool rainNeeded = false;
  bool rainMissing = false;
  std::vector<BookStatus> rainGear;    // 登记过的全部雨具及是否在包内
  bool complete() const { return missing.empty() && !rainMissing; }
  // 还没找到的东西数：缺的书/物品 + 缺雨具算一项（结果"只升不降"用它判断有没有进展）
  size_t todo() const { return missing.size() + (rainMissing ? 1 : 0); }
};

// 这一天算不算上学日：课表里那个星期几有课，或临时调整给这天加了要带的书
bool isSchoolDate(const DateTime& d, const Timetable& tt, const Overrides* ov = nullptr);

CheckResult check(const std::vector<Book>& books,
                  const Timetable& tt,
                  const Overrides& ov,
                  const DateTime& now,
                  int cutoffHour,
                  const std::set<std::string>& presentEpcs,
                  bool rainExpected = false);

}  // namespace bag
