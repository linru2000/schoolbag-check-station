// Weather — 从 Open-Meteo 取未来 8 天的逐小时降水预报，按天汇总白天（6~18 点）的降水概率。
// 取数在单独的 FreeRTOS 任务里做（HTTP 要一两秒），不卡主循环；结果用互斥量保护。
// 接口免费、不要密钥、明文 HTTP：http://api.open-meteo.com/v1/forecast
#pragma once
#include <Arduino.h>
#include <string>
#include <cmath>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

class Weather {
 public:
  struct Day {
    char  date[11] = {0};   // "2026-11-08"
    int   prob = -1;        // 白天最大降水概率 %，-1 = 接口没给
    float mm = 0;           // 白天累计降水量 mm
    float tmin = NAN;       // 当天最低/最高气温 ℃，NAN = 没给（屏幕上的温度环用）
    float tmax = NAN;
  };
  static const int DAYS = 8;

  void begin();
  // 主循环里调：联网后立刻取一次，之后每小时刷新。
  // 失败后先查一遍网络通不通（netDiag），10 秒后重试；连着失败 FAST_RETRIES 次以后改成 2 分钟重试一次。
  void loop(bool online, double lat, double lon);
  static const int FAST_RETRIES = 3;
  void refreshNow() { nextAt_ = 0; force_ = true; }   // 改了经纬度后重新取
  void setTaskCore(int core) { core_ = core; }        // 诊断：取数任务固定在哪个核（-1 不固定）
  void setInline(bool on) { inline_ = on; }           // 诊断：不开任务，直接在调用 loop() 的任务里取（会卡住几秒）
  void setStackSize(uint32_t bytes) { stack_ = bytes; }
  uint32_t stackSize() const { return stack_; }
  uint32_t stackFreeMin() const { return stackFreeMin_; }   // 取数任务结束时量到的栈历史最小剩余（字节），0 = 还没跑完过

  bool lookup(const std::string& date, Day& out);     // 没有这天的数据返回 false
  bool hasData();
  bool busy() const { return busy_; }                  // 正在取数（HTTP 请求进行中）；查网络的那几秒不算
  // 还没有任何预报，但正在取或者马上会再试（屏幕和网页显示"获取中"而不是"未取到"）
  bool fetching();
  int  failCount() const { return failCount_; }        // 连续失败次数，成功后清零
  String netDiag();                                    // 上次失败后查到的网络状况，如"外网通，但连不上天气服务器"
  int  retryInSec() const;                             // 离下次尝试还有几秒，-1 = 正在取/不适用
  uint32_t eventSeq() const { return eventSeq_; }      // 每完成一次尝试（成功或失败）加一，主循环据此记日志
  void setTestFail(bool on) { testFail_ = on; }        // 诊断：不发请求，直接当成超时（验证重试和提示用）
  uint32_t lastOkMs() const { return lastOkMs_; }      // 上次成功的 millis()，0 = 还没成功过
  String   lastError();

 private:
  static void taskEntry(void* arg);
  void fetch();
  String checkNet();

  SemaphoreHandle_t mu_ = nullptr;
  Day      days_[DAYS];
  int      count_ = 0;
  String   err_;
  String   diag_;
  volatile bool     busy_ = false;
  volatile bool     working_ = false;      // 取数任务还没结束（含失败后查网络）
  volatile bool     online_ = false;
  volatile int      failCount_ = 0;
  volatile uint32_t eventSeq_ = 0;
  bool     testFail_ = false;
  volatile bool     force_ = false;
  volatile uint32_t lastOkMs_ = 0;
  uint32_t nextAt_ = 0;
  double   lat_ = 0, lon_ = 0;
  int      core_ = -1;
  bool     inline_ = false;
  uint32_t stack_ = 8192;
  volatile uint32_t stackFreeMin_ = 0;
};
