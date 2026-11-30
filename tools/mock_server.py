#!/usr/bin/env python3
"""书包检查站 —— 前端联调用假后端（仅标准库）。

用法：
    python3 -I tools/mock_server.py [--port 8080] [--scenario ok|missing|idle|enroll]

GET /          -> firmware/data/index.html
GET /api/state -> 当前假状态（根据 --scenario 生成，随 books/timetable/overrides 的修改实时重算）
GET/PUT /api/books /api/timetable /api/overrides /api/config
POST /api/enroll/start /api/enroll/stop /api/check
POST /api/update -> 假 OTA：收下 .bin（只查 0xE9 头），"重启" 3 秒内 /api/state 不响应，之后 fw.built 变成新值
POST /api/page   -> 假的网页更新，只回字节数

不实现 WebSocket，页面会自动退化为轮询。
"""
import argparse
import copy
import datetime
import json
import os
import re
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INDEX = os.path.join(ROOT, "firmware", "data", "index.html")

WEEKDAYS = ["mon", "tue", "wed", "thu", "fri", "sat", "sun"]
WEEKDAY_CN = {"mon": "周一", "tue": "周二", "wed": "周三", "thu": "周四",
              "fri": "周五", "sat": "周六", "sun": "周日"}
EPC_RE = re.compile(r"^[0-9A-F]{8,64}$")

# ---------------------------------------------------------------- 假数据
WIFI = {"mode": "sta", "ssid": "Base", "ip": "192.168.110.78", "rssi": -58, "ap": False, "apSsid": "shubao-setup",
        "hostname": "shubao", "state": "idle", "trySsid": "", "error": "", "saved": ["Base"]}
BOOKS = [
    {"epc": "E20000172217019923902170", "name": "语文课本", "subject": "语文"},
    {"epc": "E20000172217019923902171", "name": "数学课本", "subject": "数学"},
    {"epc": "E20000172217019923902172", "name": "英语课本", "subject": "英语"},
    {"epc": "E20000172217019923902173", "name": "科学课本", "subject": "科学"},
    {"epc": "E20000172217019923902174", "name": "数学练习册", "subject": "数学"},
    {"epc": "E20000172217019923902175", "name": "美术本", "subject": "美术"},
    {"epc": "E20000172217019923902176", "name": "水杯", "subject": "物品", "kind": "daily"},
    {"epc": "E20000172217019923902177", "name": "书包", "subject": "书包", "kind": "bag"},
]

TIMETABLE = {
    "subjects": ["语文", "数学", "英语", "科学", "体育", "美术", "音乐", "道法"],
    "days": {
        "mon": ["语文", "数学", "英语", "体育"],
        "tue": ["语文", "数学", "科学", "美术"],
        "wed": ["语文", "数学", "英语", "音乐", "道法"],
        "thu": ["语文", "数学", "英语", "科学"],
        "fri": ["数学", "英语", "体育", "美术"],
    },
}

OVERRIDES = {
    "2026-11-03": {"addBooks": ["E20000172217019923902175"], "removeSubjects": ["体育"]},
}

CONFIG = {"cutoffHour": 18, "power": 20, "hostname": "shubao"}

UNKNOWN_EPC = "E2801191A50300584D7B2C9F"
ENROLL_CANDIDATES = ["E2801191A50300584D7B2C9F", "E2801191A50300584D7B2CA3"]

LOCK = threading.Lock()
STATE = {
    "scenario": "missing",
    "enroll_active": False,
    "enroll_candidates": [],
    "checking_until": None,
    "fw_built": "2026-10-30 12:00:00",   # 假 OTA 后换成上传时刻
    "fw_partition": "app0",
    "rebooting_until": None,
}


# ---------------------------------------------------------------- 状态计算
def target_day(now):
    """cutoffHour 之后看明天，否则看今天；周末顺延到下周一。"""
    today = now.date()
    d = today
    if now.hour >= int(CONFIG.get("cutoffHour", 18)):
        d = d + datetime.timedelta(days=1)
    while d.weekday() >= 5:
        d = d + datetime.timedelta(days=1)
    wd = WEEKDAYS[d.weekday()]
    delta = (d - today).days
    if delta == 0:
        prefix = "今天"
    elif delta == 1:
        prefix = "明天"
    else:
        prefix = "%d月%d日" % (d.month, d.day)
    return {"date": d.isoformat(), "weekday": wd, "label": "%s · %s" % (prefix, WEEKDAY_CN[wd])}


def compute_required(target):
    subjects = list(TIMETABLE["days"].get(target["weekday"], []))
    ov = OVERRIDES.get(target["date"], {})
    for s in ov.get("removeSubjects", []):
        if s in subjects:
            subjects.remove(s)
    required = [b for b in BOOKS if b.get("kind", "book") == "book" and b["subject"] in subjects]
    required += [b for b in BOOKS if b.get("kind") == "daily"]
    for epc in ov.get("addBooks", []):
        if not any(b["epc"] == epc for b in required):
            b = next((x for x in BOOKS if x["epc"] == epc), None)
            if b and b.get("kind") != "bag":
                required.append(b)
    return subjects, required


def build_state():
    now = datetime.datetime.now().replace(microsecond=0)
    target = target_day(now)
    subjects, required = compute_required(target)
    scenario = STATE["scenario"]

    mode = {"ok": "result", "missing": "result", "idle": "idle", "enroll": "enroll"}[scenario]
    if STATE["checking_until"] and now < STATE["checking_until"]:
        mode = "checking"
    elif STATE["checking_until"]:
        STATE["checking_until"] = None
        if scenario == "idle":
            STATE["scenario"] = scenario = "ok"
            mode = "result"
    if STATE["enroll_active"]:
        mode = "enroll"

    present_epcs = set()
    extra, unknown = [], []
    if mode in ("result", "checking"):
        if scenario == "missing":
            # 缺 2 本（required 的后两本），多带 1 本，1 个未知标签
            present_epcs = set(b["epc"] for b in required[:-2]) if len(required) > 2 else set()
            extra = [b for b in BOOKS if b["epc"] not in set(x["epc"] for x in required)][:1]
            unknown = [UNKNOWN_EPC]
        else:
            present_epcs = set(b["epc"] for b in required)

    req_out = [dict(b, present=(b["epc"] in present_epcs)) for b in required]
    missing = [b for b in required if b["epc"] not in present_epcs]

    return {
        "mode": mode,
        "time": now.isoformat(),
        "target": target,
        "subjects": subjects,
        "required": req_out,
        "missing": missing,
        "extra": extra,
        "unknown": unknown,
        "reader": {"ok": True, "fw": "5.3.7", "type": 7, "power": CONFIG.get("power", 20)},
        "fw": {"version": "1.1.0", "built": STATE["fw_built"], "chip": "ESP32-S3", "flashSize": 8388608,
               "sketchSize": 1526896, "partition": STATE["fw_partition"], "ota": True},
        "enroll": {"active": STATE["enroll_active"],
                   "candidates": list(STATE["enroll_candidates"])},
    }


# ---------------------------------------------------------------- 校验
class Bad(Exception):
    pass


def validate_books(data):
    if not isinstance(data, list):
        raise Bad("books 必须是数组")
    seen = set()
    out = []
    for i, b in enumerate(data):
        if not isinstance(b, dict):
            raise Bad("第 %d 项不是对象" % (i + 1))
        epc = str(b.get("epc", "")).strip().upper()
        name = str(b.get("name", "")).strip()
        subject = str(b.get("subject", "")).strip()
        kind = str(b.get("kind", "book")).strip() or "book"
        if kind not in ("book", "daily", "rain", "bag"):
            raise Bad("kind 只能是 book/daily/rain/bag：%s" % kind)
        if not EPC_RE.match(epc):
            raise Bad("EPC 格式不对：%s" % epc)
        if epc in seen:
            raise Bad("EPC 重复：%s" % epc)
        if not name:
            raise Bad("书名不能为空（%s）" % epc)
        if len(name) > 40:
            raise Bad("书名太长")
        seen.add(epc)
        out.append({"epc": epc, "name": name, "subject": subject, "kind": kind})
    if len(out) > 64:
        raise Bad("最多 64 本书")
    return out


def validate_timetable(data):
    if not isinstance(data, dict):
        raise Bad("timetable 必须是对象")
    subjects = data.get("subjects")
    days = data.get("days")
    if not isinstance(subjects, list) or not all(isinstance(s, str) and s.strip() for s in subjects):
        raise Bad("subjects 必须是非空字符串数组")
    subjects = [s.strip() for s in subjects]
    if len(set(subjects)) != len(subjects):
        raise Bad("科目重复")
    if not isinstance(days, dict):
        raise Bad("days 必须是对象")
    out_days = {}
    for d in ("mon", "tue", "wed", "thu", "fri"):
        lst = days.get(d, [])
        if not isinstance(lst, list):
            raise Bad("days.%s 必须是数组" % d)
        for s in lst:
            if s not in subjects:
                raise Bad("%s 含未知科目：%s" % (WEEKDAY_CN[d], s))
        out_days[d] = list(lst)
    return {"subjects": subjects, "days": out_days}


def validate_overrides(data):
    if not isinstance(data, dict):
        raise Bad("overrides 必须是对象")
    out = {}
    for date, ov in data.items():
        try:
            datetime.date.fromisoformat(date)
        except ValueError:
            raise Bad("日期格式不对：%s" % date)
        if not isinstance(ov, dict):
            raise Bad("%s 的内容不是对象" % date)
        add = ov.get("addBooks", [])
        rem = ov.get("removeSubjects", [])
        if not isinstance(add, list) or not isinstance(rem, list):
            raise Bad("addBooks/removeSubjects 必须是数组")
        known = set(b["epc"] for b in BOOKS)
        for epc in add:
            if epc not in known:
                raise Bad("addBooks 含未登记的 EPC：%s" % epc)
        for s in rem:
            if not isinstance(s, str):
                raise Bad("removeSubjects 必须是字符串")
        if not add and not rem:
            continue
        out[date] = {"addBooks": list(add), "removeSubjects": list(rem)}
    return out


def validate_config(data):
    if not isinstance(data, dict):
        raise Bad("config 必须是对象")
    out = dict(CONFIG)
    if "cutoffHour" in data:
        h = data["cutoffHour"]
        if not isinstance(h, int) or not 0 <= h <= 23:
            raise Bad("cutoffHour 必须是 0-23 的整数")
        out["cutoffHour"] = h
    if "power" in data:
        p = data["power"]
        if not isinstance(p, int) or not 0 <= p <= 30:
            raise Bad("power 必须是 0-30 的整数")
        out["power"] = p
    if "hostname" in data:
        hn = str(data["hostname"]).strip()
        if not re.match(r"^[a-z0-9-]{1,32}$", hn):
            raise Bad("hostname 只能是小写字母、数字、连字符")
        out["hostname"] = hn
    return out


# ---------------------------------------------------------------- HTTP
class Handler(BaseHTTPRequestHandler):
    server_version = "shubao-mock/0.1"

    def log_message(self, fmt, *args):
        sys.stderr.write("%s %s\n" % (self.command, self.path))

    def _send_json(self, obj, status=200):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _read_json(self):
        n = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(n) if n else b""
        if not raw:
            raise Bad("请求体为空")
        try:
            return json.loads(raw.decode("utf-8"))
        except (ValueError, UnicodeDecodeError):
            raise Bad("JSON 解析失败")

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        if path in ("/", "/index.html"):
            try:
                with open(INDEX, "rb") as f:
                    body = f.read()
            except OSError:
                body = "<h1>index.html 不存在</h1><p>%s</p>" % INDEX
                body = body.encode("utf-8")
                self.send_response(404)
            else:
                self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)
            return
        with LOCK:
            if path == "/api/state":
                if STATE.get("rebooting_until") and datetime.datetime.now() < STATE["rebooting_until"]:
                    self.close_connection = True   # 模拟板子重启中：直接断开
                    return
                return self._send_json(build_state())
            if path == "/api/books":
                return self._send_json(BOOKS)
            if path == "/api/timetable":
                return self._send_json(TIMETABLE)
            if path == "/api/overrides":
                return self._send_json(OVERRIDES)
            if path == "/api/config":
                return self._send_json(CONFIG)
            if path == "/api/wifi/scan":
                return self._send_json({"scanning": False, "networks": [
                    {"ssid": "Base", "rssi": -52, "open": False},
                    {"ssid": "手机热点", "rssi": -67, "open": False},
                    {"ssid": "Guest", "rssi": -81, "open": True}]})
            if path == "/api/wifi":
                return self._send_json(WIFI)
        self._send_json({"error": "not found"}, 404)

    def do_DELETE(self):
        from urllib.parse import urlparse, parse_qs
        u = urlparse(self.path)
        if u.path == "/api/wifi":
            ssid = (parse_qs(u.query).get("ssid") or [""])[0]
            with LOCK:
                WIFI["saved"] = [n for n in WIFI["saved"] if n != ssid]
            return self._send_json({"ok": True})
        self._send_json({"error": "not found"}, 404)

    def do_PUT(self):
        global BOOKS, TIMETABLE, OVERRIDES, CONFIG
        path = self.path.split("?", 1)[0]
        try:
            data = self._read_json()
            with LOCK:
                if path == "/api/books":
                    BOOKS = validate_books(data)
                    # 书被删掉后清理 overrides 里的引用
                    known = set(b["epc"] for b in BOOKS)
                    for ov in OVERRIDES.values():
                        ov["addBooks"] = [e for e in ov.get("addBooks", []) if e in known]
                    return self._send_json(BOOKS)
                if path == "/api/timetable":
                    TIMETABLE = validate_timetable(data)
                    return self._send_json(TIMETABLE)
                if path == "/api/overrides":
                    OVERRIDES = validate_overrides(data)
                    return self._send_json(OVERRIDES)
                if path == "/api/config":
                    CONFIG = validate_config(data)
                    return self._send_json(CONFIG)
            self._send_json({"error": "not found"}, 404)
        except Bad as e:
            self._send_json({"error": str(e)}, 400)

    def do_POST(self):
        path = self.path.split("?", 1)[0]
        # 读掉请求体（可能为空）
        n = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(n) if n else b""
        if path == "/api/wifi":
            # 假的试连：名字里带 "错" 或密码是 wrongpass 就失败，否则成功并记住（最多 3 个）
            from urllib.parse import parse_qs
            f = parse_qs(raw.decode("utf-8", "replace"), keep_blank_values=True)
            ssid = (f.get("ssid") or [""])[0]
            pw = (f.get("pass") or [""])[0]
            if not ssid:
                return self._send_json({"error": "网络名称不能为空"}, 400)
            with LOCK:
                WIFI["trySsid"] = ssid
                if "错" in ssid or pw == "wrongpass":
                    WIFI["state"] = "failed"
                    WIFI["error"] = "连不上，多半是密码不对"
                else:
                    WIFI["state"] = "ok"
                    WIFI["error"] = ""
                    WIFI["ssid"] = ssid
                    WIFI["saved"] = ([ssid] + [n for n in WIFI["saved"] if n != ssid])[:3]
            return self._send_json({"ok": True})
        if path == "/api/time":
            return self._send_json({"ok": True})
        if path == "/api/update":
            # 从 multipart 里找文件内容：第一个空行之后到结尾 boundary 之前
            ctype = self.headers.get("Content-Type") or ""
            m = re.search(r"boundary=([^;]+)", ctype)
            if not m:
                return self._send_json({"ok": False, "error": "没有收到固件文件"}, 400)
            tail = ("\r\n--" + m.group(1).strip('"') + "--").encode()
            head_end = raw.find(b"\r\n\r\n")
            data = raw[head_end + 4:] if head_end >= 0 else b""
            if data.endswith(tail + b"\r\n"):
                data = data[:-len(tail) - 2]
            elif data.endswith(tail):
                data = data[:-len(tail)]
            if len(data) < 16 or data[0] != 0xE9:
                return self._send_json({"ok": False, "error": "不是 ESP32 固件文件（请选 .pio/build/esp32s3/firmware.bin）"}, 400)
            with LOCK:
                STATE["rebooting_until"] = datetime.datetime.now() + datetime.timedelta(seconds=3)
                STATE["fw_built"] = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
                STATE["fw_partition"] = "app1" if STATE.get("fw_partition") == "app0" else "app0"
            return self._send_json({"ok": True, "bytes": len(data), "restart": True})
        if path == "/api/page":   # 假的网页更新：只数字节，不真写文件
            head_end = raw.find(b"\r\n\r\n")
            data = raw[head_end + 4:] if head_end >= 0 else b""
            if not data.lower().startswith(b"<!doctype"):
                return self._send_json({"ok": False, "error": "不是网页文件（应以 <!DOCTYPE 开头）"}, 400)
            return self._send_json({"ok": True, "bytes": len(data)})
        with LOCK:
            if path == "/api/enroll/start":
                STATE["enroll_active"] = True
                STATE["enroll_candidates"] = []
                # 模拟 1.5 秒后陆续读到候选标签
                known = set(b["epc"] for b in BOOKS)
                cands = [e for e in ENROLL_CANDIDATES if e not in known]

                def feed(i=0):
                    with LOCK:
                        if not STATE["enroll_active"] or i >= len(cands):
                            return
                        if cands[i] not in STATE["enroll_candidates"]:
                            STATE["enroll_candidates"].append(cands[i])
                    threading.Timer(1.5, feed, args=(i + 1,)).start()

                threading.Timer(1.5, feed).start()
                return self._send_json({"ok": True})
            if path == "/api/enroll/stop":
                STATE["enroll_active"] = False
                return self._send_json({"ok": True})
            if path == "/api/check":
                STATE["enroll_active"] = False
                STATE["checking_until"] = datetime.datetime.now() + datetime.timedelta(seconds=2)
                return self._send_json({"ok": True})
        self._send_json({"error": "not found"}, 404)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--scenario", choices=["ok", "missing", "idle", "enroll"], default="missing")
    args = ap.parse_args()
    STATE["scenario"] = args.scenario
    if args.scenario == "enroll":
        STATE["enroll_active"] = True
        STATE["enroll_candidates"] = list(ENROLL_CANDIDATES)
    srv = ThreadingHTTPServer(("0.0.0.0", args.port), Handler)
    print("书包检查站 mock: http://localhost:%d  (scenario=%s)" % (args.port, args.scenario))
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
