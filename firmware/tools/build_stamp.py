# PlatformIO 编译前脚本：每次编译把当前时间写进 include/BuildStamp.h（FW_BUILT），
# 固件在 GET /api/state 的 fw.built 里返回，用来确认 OTA 升级后跑的是新固件。
# include/BuildStamp.h 是生成文件，不用手改。
import datetime
import os

Import("env")  # noqa: F821  (PlatformIO 注入)

stamp = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
inc_dir = env.subst("$PROJECT_INCLUDE_DIR")
os.makedirs(inc_dir, exist_ok=True)
with open(os.path.join(inc_dir, "BuildStamp.h"), "w") as f:
    f.write("// 自动生成（tools/build_stamp.py），勿手改\n#pragma once\n#define FW_BUILT \"%s\"\n" % stamp)
print("[build_stamp] FW_BUILT = %s" % stamp)
