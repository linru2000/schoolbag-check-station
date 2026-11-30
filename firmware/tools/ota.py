#!/usr/bin/python3
"""网页 OTA 升级书包检查站固件（只用标准库）。

用法：
  /usr/bin/python3 firmware/tools/ota.py 192.168.110.78              # 升级固件
  /usr/bin/python3 firmware/tools/ota.py 192.168.110.78 --page       # 升级固件，然后把 data/index.html 也传上去
  /usr/bin/python3 firmware/tools/ota.py 192.168.110.78 --only-page  # 只更新网页（不用 uploadfs，数据不丢）
  /usr/bin/python3 firmware/tools/ota.py shubao.local --bin 某个/firmware.bin

流程：GET /api/state 记下当前版本 → POST /api/update 上传 .bin → 等板子重启 →
      反复 GET /api/state，直到板子重启进新固件（编译时间或分区变了、uptime 归零）或超时 →（--page）POST /api/page 上传 index.html。
退出码 0 = 成功并确认；1 = 失败。
"""
import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.request
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_BIN = os.path.normpath(os.path.join(HERE, "..", ".pio", "build", "esp32s3", "firmware.bin"))
DEFAULT_PAGE = os.path.normpath(os.path.join(HERE, "..", "data", "index.html"))
CHIP_IDS = {0x0000: "ESP32", 0x0002: "ESP32-S2", 0x0005: "ESP32-C3", 0x0009: "ESP32-S3",
            0x000C: "ESP32-C2", 0x000D: "ESP32-C6", 0x0010: "ESP32-H2"}


def get_state(base, timeout=4):
    with urllib.request.urlopen(base + "/api/state", timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8"))


def fw_line(st):
    f = st.get("fw") or {}
    if not f:
        return "（旧固件，/api/state 里没有 fw 字段）"
    return "%s · %s · %s · 跑在 %s" % (f.get("version"), f.get("built"), f.get("chip"), f.get("partition"))


def check_bin(path):
    with open(path, "rb") as fh:
        head = fh.read(16)
        size = os.fstat(fh.fileno()).st_size
    if len(head) < 16 or head[0] != 0xE9:
        sys.exit("%s 不是 ESP32 固件镜像（第 1 字节应为 0xE9）" % path)
    chip = head[12] | (head[13] << 8)
    return size, CHIP_IDS.get(chip, "0x%04x" % chip)


def post_file(base, api, path, field, filename, timeout):
    """multipart 上传一个文件，返回板子的 JSON；非 ok 直接退出"""
    boundary = "----shubao" + uuid.uuid4().hex
    with open(path, "rb") as fh:
        data = fh.read()
    body = b"".join([
        ("--%s\r\n" % boundary).encode(),
        ('Content-Disposition: form-data; name="%s"; filename="%s"\r\n' % (field, filename)).encode(),
        b"Content-Type: application/octet-stream\r\n\r\n",
        data,
        ("\r\n--%s--\r\n" % boundary).encode(),
    ])
    req = urllib.request.Request(base + api, data=body, method="POST")
    req.add_header("Content-Type", "multipart/form-data; boundary=" + boundary)
    req.add_header("Content-Length", str(len(body)))
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            resp = json.loads(r.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        try:
            msg = json.loads(e.read().decode("utf-8")).get("error")
        except Exception:
            msg = None
        if e.code == 404:
            msg = "板子上的固件没有 %s 接口，先升级固件" % api
        sys.exit("板子拒绝了 %s：%s" % (filename, msg or ("HTTP %d" % e.code)))
    except Exception as e:  # 连接断开、超时
        sys.exit("上传 %s 失败：%s" % (filename, e))
    if not resp.get("ok"):
        sys.exit("板子报错：%s" % resp.get("error"))
    resp.setdefault("bytes", len(data))
    return resp


def upload(base, path, timeout):
    # 门口 Wi-Fi 偶尔掉包，上传中途断了板子会报"校验失败：Could Not Activate The Firmware"，
    # 旧固件不受影响，自动再试一次
    for attempt in (1, 2):
        t0 = time.time()
        try:
            resp = post_file(base, "/api/update", path, "firmware", "firmware.bin", timeout)
            break
        except SystemExit as e:
            msg = str(e)
            if attempt == 2 or not ("校验失败" in msg or "上传 firmware.bin 失败" in msg):
                raise
            print("%s\n上传没成功，3 秒后再试一次…" % msg)
            time.sleep(3)
    print("上传并写入完成：%d 字节，用时 %.1f 秒，板子正在重启…" % (resp["bytes"], time.time() - t0))


def upload_page(base, path, timeout):
    if not os.path.isfile(path):
        sys.exit("找不到网页文件 %s" % path)
    with open(path, "rb") as fh:
        if not fh.read(9).lower().startswith(b"<!doctype"):
            sys.exit("%s 不像网页（应以 <!DOCTYPE 开头）" % path)
    resp = post_file(base, "/api/page", path, "page", "index.html", timeout)
    print("网页已更新：%d 字节（手机上刷新一下页面）" % resp["bytes"])


def wait_back(base, before, timeout):
    """等板子重启进新固件。重传同一个固件时编译时间不变，所以还看分区切换（app0↔app1）和 uptime 归零。"""
    before_fw = before.get("fw") or {}
    before_up = before.get("uptime") or 0
    t0 = time.time()
    time.sleep(3)
    while time.time() - t0 < timeout:
        try:
            st = get_state(base)
        except Exception:
            time.sleep(1.5)
            continue
        fw = st.get("fw") or {}
        rebooted = (fw.get("built") and fw.get("built") != before_fw.get("built")) \
            or (fw.get("partition") and fw.get("partition") != before_fw.get("partition")) \
            or (st.get("uptime") is not None and st["uptime"] < before_up + (time.time() - t0) - 5)
        if rebooted:
            return st
        time.sleep(1.5)   # 还是旧固件在回应（重启前），继续等
    return None


def main():
    ap = argparse.ArgumentParser(description="网页 OTA 升级书包检查站固件")
    ap.add_argument("host", help="设备地址，如 192.168.110.78 或 shubao.local")
    ap.add_argument("--bin", default=DEFAULT_BIN, help="固件文件，默认 %s" % DEFAULT_BIN)
    ap.add_argument("--timeout", type=int, default=90, help="等板子重启回来的秒数（默认 90）")
    ap.add_argument("--page", action="store_true", help="固件升级确认后，再把 data/index.html 传到板子（POST /api/page）")
    ap.add_argument("--only-page", action="store_true", help="只更新网页，不动固件")
    ap.add_argument("--html", default=DEFAULT_PAGE, help="网页文件，默认 %s" % DEFAULT_PAGE)
    a = ap.parse_args()

    base = a.host if a.host.startswith("http") else "http://" + a.host
    base = base.rstrip("/")
    if a.only_page:
        upload_page(base, a.html, timeout=60)
        return
    if not os.path.isfile(a.bin):
        sys.exit("找不到 %s，先 cd firmware && pio run -e esp32s3" % a.bin)
    size, chip = check_bin(a.bin)
    print("固件文件：%s（%.2f MB，%s）" % (a.bin, size / 1048576, chip))

    try:
        st = get_state(base)
    except Exception as e:
        sys.exit("连不上 %s：%s" % (base, e))
    fw = st.get("fw") or {}
    print("板子当前：%s" % fw_line(st))
    if not fw:
        sys.exit("板子上的固件还没有 OTA 功能，第一次要接 USB 烧：cd firmware && pio run -e esp32s3 -t upload")
    if not fw.get("ota"):
        sys.exit("板子的分区表没有第二个 app 分区，不能 OTA；接 USB 用 partitions_ota.csv 烧一次固件")
    if fw.get("chip") and chip != fw["chip"]:
        sys.exit("固件是给 %s 的，板子是 %s" % (chip, fw["chip"]))
    print("开始上传…")
    upload(base, a.bin, timeout=max(60, a.timeout))
    st2 = wait_back(base, st, a.timeout)
    if st2 is None:
        sys.exit("%d 秒内没等到新固件回应。可能还在启动、Wi-Fi 没连上，或者新固件启动失败（看灯、接串口）。" % a.timeout)
    print("升级成功，板子现在：%s" % fw_line(st2))
    if a.page:
        upload_page(base, a.html, timeout=60)


if __name__ == "__main__":
    main()
