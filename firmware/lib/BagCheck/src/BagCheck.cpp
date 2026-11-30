#include "BagCheck.h"
#include <algorithm>
#include <cstdio>

namespace bag {

static const char* kKeys[7] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
static const char* kCn[7]   = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};

const char* weekdayKey(int w) { return (w >= 0 && w < 7) ? kKeys[w] : "?"; }
const char* weekdayCn(int w)  { return (w >= 0 && w < 7) ? kCn[w] : "?"; }

bool isValidKind(const std::string& k) { return k == "book" || k == "daily" || k == "rain" || k == "bag"; }

std::set<std::string> bagEpcs(const std::vector<Book>& books) {
  std::set<std::string> out;
  for (const auto& b : books) if (b.kind == "bag") out.insert(b.epc);
  return out;
}

int weekdayIndex(const std::string& key) {
  for (int i = 0; i < 7; ++i) if (key == kKeys[i]) return i;
  return -1;
}

std::string formatDate(int y, int m, int d) {
  char buf[16];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d", y, m, d);
  return buf;
}

std::string formatDateTime(const DateTime& dt) {
  char buf[24];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
           dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second);
  return buf;
}

static bool isLeap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
static int daysInMonth(int y, int m) {
  static const int d[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m == 2 && isLeap(y)) return 29;
  return d[m - 1];
}

DateTime addDays(const DateTime& dt, int n) {
  DateTime r = dt;
  for (int i = 0; i < n; ++i) {
    r.day++;
    if (r.day > daysInMonth(r.year, r.month)) {
      r.day = 1;
      r.month++;
      if (r.month > 12) { r.month = 1; r.year++; }
    }
    r.weekday = (r.weekday + 1) % 7;
  }
  return r;
}

bool Timetable::isSchoolDay(const std::string& wd) const {
  bool anyConfigured = false;
  for (const auto& kv : days) if (!kv.second.empty()) { anyConfigured = true; break; }
  if (!anyConfigured) {
    int i = weekdayIndex(wd);
    return i >= 1 && i <= 5;
  }
  auto it = days.find(wd);
  return it != days.end() && !it->second.empty();
}

const std::vector<std::string>& Timetable::subjectsOn(const std::string& wd) const {
  static const std::vector<std::string> empty;
  auto it = days.find(wd);
  return it == days.end() ? empty : it->second;
}

bool isSchoolDate(const DateTime& d, const Timetable& tt, const Overrides* ov) {
  if (tt.isSchoolDay(weekdayKey(d.weekday))) return true;
  if (!ov) return false;
  auto it = ov->find(formatDate(d.year, d.month, d.day));
  return it != ov->end() && !it->second.addBooks.empty();
}
static bool schoolDay(const DateTime& d, const Timetable& tt, const Overrides* ov) { return isSchoolDate(d, tt, ov); }

Target computeTarget(const DateTime& now, int cutoffHour, const Timetable& tt, const Overrides* ov) {
  Target t;
  int ahead = 0;
  bool todayOk = now.hour < cutoffHour && schoolDay(now, tt, ov);
  if (!todayOk) {
    for (ahead = 1; ahead <= 7; ++ahead) {
      if (schoolDay(addDays(now, ahead), tt, ov)) break;
    }
    if (ahead > 7) ahead = 1;  // 一周都没课：退化为明天
  }
  DateTime d = addDays(now, ahead);
  t.daysAhead = ahead;
  t.date = formatDate(d.year, d.month, d.day);
  t.weekday = weekdayKey(d.weekday);
  std::string prefix;
  if (ahead == 0) prefix = "今天";
  else if (ahead == 1) prefix = "明天";
  else if (ahead == 2) prefix = "后天";
  else {
    char buf[24];
    snprintf(buf, sizeof(buf), "%d月%d日", d.month, d.day);
    prefix = buf;
  }
  t.label = prefix + " · " + weekdayCn(d.weekday);
  return t;
}

CheckResult check(const std::vector<Book>& books, const Timetable& tt, const Overrides& ov,
                  const DateTime& now, int cutoffHour, const std::set<std::string>& present,
                  bool rainExpected) {
  CheckResult r;
  r.target = computeTarget(now, cutoffHour, tt, &ov);

  const Override* o = nullptr;
  auto oit = ov.find(r.target.date);
  if (oit != ov.end()) o = &oit->second;

  // 科目：课表 − removeSubjects
  for (const auto& s : tt.subjectsOn(r.target.weekday)) {
    bool removed = o && std::find(o->removeSubjects.begin(), o->removeSubjects.end(), s) != o->removeSubjects.end();
    if (!removed && std::find(r.subjects.begin(), r.subjects.end(), s) == r.subjects.end()) r.subjects.push_back(s);
  }

  // 需要的书：科目匹配（按科目顺序）+ 每日物品 + addBooks
  std::set<std::string> requiredEpc;
  auto add = [&](const Book& b) {
    if (requiredEpc.count(b.epc) || b.kind == "bag") return;
    requiredEpc.insert(b.epc);
    r.required.push_back({b, present.count(b.epc) > 0});
  };
  for (const auto& s : r.subjects)
    for (const auto& b : books) if (b.kind == "book" && b.subject == s) add(b);
  for (const auto& b : books) if (b.kind == "daily") add(b);
  if (o) {
    for (const auto& epc : o->addBooks) {
      auto bit = std::find_if(books.begin(), books.end(), [&](const Book& b) { return b.epc == epc; });
      if (bit == books.end()) continue;  // 登记里没有这本书，忽略
      add(*bit);
    }
  }

  for (const auto& bs : r.required) if (!bs.present) r.missing.push_back(bs.book);

  // 雨具：有雨时任带一件即可。临时调整里点名要带的那件雨具已经算在 required 里，这里照样计入"带了雨具"
  r.rainExpected = rainExpected;
  bool anyRain = false;
  for (const auto& b : books) {
    if (b.kind != "rain") continue;
    bool here = present.count(b.epc) > 0;
    r.rainGear.push_back({b, here});
    if (here) anyRain = true;
  }
  r.rainNeeded = rainExpected && !r.rainGear.empty();
  r.rainMissing = r.rainNeeded && !anyRain;

  // 多带 / 未知
  for (const auto& epc : present) {
    if (requiredEpc.count(epc)) continue;
    auto bit = std::find_if(books.begin(), books.end(), [&](const Book& b) { return b.epc == epc; });
    if (bit == books.end()) r.unknown.push_back(epc);
    else if (bit->kind != "bag" && bit->kind != "rain") r.extra.push_back(*bit);  // 晴天带了伞不算多带
  }
  return r;
}

}  // namespace bag
