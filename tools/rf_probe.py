#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
rf_probe.py —— 超频汇 CPH-305F (UHF RFID 读写器) 串口联调工具（Mac 侧）。

用途：硬件到货当天验证协议、看标签、调功率。只依赖标准库 + pyserial（selftest 不需要 pyserial）。

协议要点（已核对厂家文档 v4.0.5、C#/Java SDK 和真机日志）：
  * 串口 115200 8N1。
  * 帧 = 'R'(0x52) 'F'(0x46)
        + 帧类型 1B   (0 命令 / 1 响应 / 2 通知)
        + 设备地址 2B (大端，默认 00 00)
        + 帧码 1B
        + 参数长度 2B (大端, = 参数区字节数)
        + 参数区 (TLV 序列，可嵌套)
        + 校验 1B
  * 校验 = 从 'R' 到校验前一字节逐字节求和取低 8 位，再取反加一（即 (-sum) & 0xFF）。
        例：52 46 00 00 00 40 00 00 -> 28
  * TLV = 类型 1B + 长度 1B + 值 NB。
        0x07 状态(1B, 0=成功)   0x20 软件版本(3B 主.次.修)   0x21 设备类型(1B)
        0x23 工作参数(15B，见 WORK_PARAM_FIELDS)
        0x50 单标签(嵌套：0x01 EPC / 0x05 RSSI 1B / 0x06 时间 / 0x04 TID / 0x02 User)
  * 命令帧码：0x40 查版本  0x42 查工作参数  0x41 设工作参数(参数区就是一个 0x23 TLV)
             0x21 开始连续盘存  0x22 盘存一次  0x23 停止盘存  0x10 重启
  * 标签上报 = 通知帧(类型 2) 帧码 0x80，参数区 N 个 0x50 TLV（一帧可带多张标签）。
    0x22 的回应既可能是帧码 0x22 的响应帧里直接带 N 个 0x50，也可能拆成若干 0x80 通知帧，两种都解析。
  * 接收端逐字节扫描帧头 52 46，长度异常或校验不符则前移一字节继续（同 Java SDK HandleMessage）。

子命令见 --help。ESP32 固件可对照本文件的 checksum / build_frame / FrameParser / parse_tlvs / parse_tag 实现。
"""

import argparse
import collections
import fnmatch
import glob
import sys
import time

# ---------------------------------------------------------------------------
# 常量
# ---------------------------------------------------------------------------

HEADER = b"RF"
FRAME_MIN_LEN = 9          # 头2 + 类型1 + 地址2 + 帧码1 + 长度2 + 校验1
MAX_PARAM_LEN = 255        # SDK 以 >255 作为"长度字段异常"的判据

FT_CMD, FT_RSP, FT_NOTIFY = 0, 1, 2
FRAME_TYPE_NAMES = {FT_CMD: "cmd", FT_RSP: "rsp", FT_NOTIFY: "notify"}

CMD_RESET = 0x10
CMD_START_INVENTORY = 0x21
CMD_INVENTORY_ONCE = 0x22
CMD_STOP_INVENTORY = 0x23
CMD_QUERY_VERSION = 0x40
CMD_SET_WORK_PARAM = 0x41
CMD_QUERY_WORK_PARAM = 0x42
NOTIFY_TAG = 0x80
NOTIFY_TAG_OFFLINE = 0x81

TLV_EPC = 0x01
TLV_USER = 0x02
TLV_TID = 0x04
TLV_RSSI = 0x05
TLV_TIME = 0x06
TLV_STATUS = 0x07
TLV_VERSION = 0x20
TLV_DEVICE_TYPE = 0x21
TLV_WORK_PARAM = 0x23
TLV_TAG = 0x50

STATUS_NAMES = {
    0x00: "SUCCESS",
    0x14: "Parameter unsupport",
    0x15: "Parameter len error",
    0x16: "Parameter context error",
    0x17: "Unsupport command",
    0x18: "Device address error",
    0x20: "Checksum error",
    0x21: "Unsupport TLV type",
    0x22: "Flash error",
    0xFF: "Internal error",
}

WORK_MODE_NAMES = {0: "active(主动)", 1: "passive(被动)", 2: "trigger(触发)"}
MEMBANK_NAMES = {0: "Reserved", 1: "EPC", 2: "TID", 3: "User", 4: "TID+EPC", 5: "USER+EPC"}

# 工作参数 TLV(0x23) 的 15 个字节，按顺序。(key, 中文说明)
WORK_PARAM_FIELDS = [
    ("version", "参数版本(照抄读回值，真机 0x06)"),
    ("power", "射频功率 dBm (0~30)"),
    ("interval", "盘存间隔 (×10ms)"),
    ("mode", "工作模式 0 主动 / 1 被动 / 2 触发"),
    ("membank", "盘存区 1=EPC"),
    ("start_addr", "盘存起始地址"),
    ("length", "盘存长度"),
    ("filter_time", "过滤时间 秒 (0=不过滤)"),
    ("addr_hi", "设备地址 高字节"),
    ("addr_lo", "设备地址 低字节"),
    ("beep", "蜂鸣器 0 关 / 1 开"),
    ("record", "记录标志"),
    ("trigger_time", "触发时间"),
    ("ant_hi", "天线标志 高字节"),
    ("ant_lo", "天线标志 低字节"),
]
WORK_PARAM_LEN = len(WORK_PARAM_FIELDS)   # 15

DEFAULT_BAUD = 115200
PORT_PATTERNS = ("/dev/cu.usbserial*", "/dev/cu.wchusbserial*")


# ---------------------------------------------------------------------------
# 工具
# ---------------------------------------------------------------------------

def hexs(data):
    """bytes -> 'AA BB CC'"""
    return " ".join("%02X" % b for b in data)


def unhex(text):
    """'52 46 00' / '524600' / '0x52,0x46' -> bytes"""
    cleaned = text.replace("0x", "").replace("0X", "")
    for ch in ",:;_-":
        cleaned = cleaned.replace(ch, " ")
    return bytes.fromhex("".join(cleaned.split()))


class ProbeError(Exception):
    """给用户看的错误（不打印堆栈）。"""


# ---------------------------------------------------------------------------
# 帧的构造与解析
# ---------------------------------------------------------------------------

def checksum(data):
    """从 'R' 到校验前一字节求和(8 位)，取反加一。"""
    return (-sum(data)) & 0xFF


def build_frame(code, params=b"", frame_type=FT_CMD, addr=0):
    """拼一帧：头 + 类型 + 地址 + 帧码 + 长度 + 参数 + 校验。"""
    params = bytes(params)
    if len(params) > 0xFFFF:
        raise ValueError("params too long")
    body = HEADER + bytes([frame_type & 0xFF, (addr >> 8) & 0xFF, addr & 0xFF, code & 0xFF,
                           (len(params) >> 8) & 0xFF, len(params) & 0xFF]) + params
    return body + bytes([checksum(body)])


def tlv(t, value):
    """拼一个 TLV。"""
    value = bytes(value)
    if len(value) > 0xFF:
        raise ValueError("TLV value too long")
    return bytes([t & 0xFF, len(value)]) + value


Frame = collections.namedtuple("Frame", "frame_type addr code params raw")


def describe_frame(f):
    return "%s addr=%04X code=0x%02X len=%d" % (
        FRAME_TYPE_NAMES.get(f.frame_type, "type%d" % f.frame_type), f.addr, f.code, len(f.params))


class FrameParser(object):
    """流式帧解析器：feed() 喂任意长度字节，返回本次完整解析出的 Frame 列表。

    规则（同厂家 Java SDK HandleMessage）：
      * 逐字节找 52 46；
      * 长度字段 > 255 视为假帧头，前移一字节；
      * 校验不符，前移一字节；
      * 数据不够则保留在缓冲区等下一次 feed。
    """

    def __init__(self, max_buffer=4096):
        self.buf = bytearray()
        self.max_buffer = max_buffer
        self.dropped = 0          # 被丢弃的字节数（统计用）

    def feed(self, data):
        self.buf.extend(data)
        frames = []
        while True:
            start = self.buf.find(HEADER)
            if start < 0:
                # 保留最后一个字节，可能是被截断的 'R'
                keep = 1 if self.buf and self.buf[-1] == HEADER[0] else 0
                self.dropped += len(self.buf) - keep
                del self.buf[:len(self.buf) - keep]
                break
            if start > 0:
                self.dropped += start
                del self.buf[:start]
            if len(self.buf) < FRAME_MIN_LEN - 1:
                break                                   # 连长度字段都没收齐
            plen = (self.buf[6] << 8) | self.buf[7]
            if plen > MAX_PARAM_LEN:
                self.dropped += 1
                del self.buf[:1]
                continue
            total = FRAME_MIN_LEN + plen
            if len(self.buf) < total:
                break                                   # 等剩余字节
            raw = bytes(self.buf[:total])
            if checksum(raw[:-1]) != raw[-1]:
                self.dropped += 1
                del self.buf[:1]
                continue
            frames.append(Frame(raw[2], (raw[3] << 8) | raw[4], raw[5], raw[8:8 + plen], raw))
            del self.buf[:total]
        if len(self.buf) > self.max_buffer:            # 防止垃圾数据无限堆积
            self.dropped += len(self.buf) - FRAME_MIN_LEN
            del self.buf[:len(self.buf) - FRAME_MIN_LEN]
        return frames


def parse_frame(raw):
    """解析单个完整帧（用于 selftest / raw 命令）。失败抛 ValueError。"""
    frames = FrameParser().feed(raw)
    if len(frames) != 1 or frames[0].raw != bytes(raw):
        raise ValueError("not a valid frame: %s" % hexs(raw))
    return frames[0]


def parse_tlvs(data):
    """把一段字节按 TLV 序列拆成 [(type, value), ...]；长度越界的尾巴直接丢弃。"""
    out = []
    i, n = 0, len(data)
    while i + 2 <= n:
        t, l = data[i], data[i + 1]
        if i + 2 + l > n:
            break
        out.append((t, bytes(data[i + 2:i + 2 + l])))
        i += 2 + l
    return out


def find_tlv(tlvs, t):
    for tt, v in tlvs:
        if tt == t:
            return v
    return None


def status_of(frame):
    """响应帧里的状态码 (None 表示没有 0x07 TLV)。"""
    v = find_tlv(parse_tlvs(frame.params), TLV_STATUS)
    return v[0] if v else None


def status_text(code):
    if code is None:
        return "no status TLV"
    return "0x%02X %s" % (code, STATUS_NAMES.get(code, "?"))


# ---- 标签 ----

Tag = collections.namedtuple("Tag", "epc rssi tid user time")


def parse_tag(value):
    """解析一个 0x50 TLV 的值（嵌套 TLV）-> Tag。EPC 为大写十六进制字符串。"""
    inner = parse_tlvs(value)
    epc = find_tlv(inner, TLV_EPC)
    rssi = find_tlv(inner, TLV_RSSI)
    tid = find_tlv(inner, TLV_TID)
    user = find_tlv(inner, TLV_USER)
    tm = find_tlv(inner, TLV_TIME)
    return Tag(epc.hex().upper() if epc else "",
               rssi[0] if rssi else None,
               tid.hex().upper() if tid else None,
               user.hex().upper() if user else None,
               tm.hex().upper() if tm else None)


def tags_in_frame(frame):
    """从一帧里取出所有标签：响应 0x22 或通知 0x80/0x81，参数区是 N 个 0x50 TLV。"""
    if not ((frame.frame_type == FT_RSP and frame.code == CMD_INVENTORY_ONCE)
            or (frame.frame_type == FT_NOTIFY and frame.code in (NOTIFY_TAG, NOTIFY_TAG_OFFLINE))):
        return []
    return [parse_tag(v) for t, v in parse_tlvs(frame.params) if t == TLV_TAG]


# ---- 版本 / 工作参数 ----

def parse_version(frame):
    """0x40 响应 -> (version_str, device_type)。"""
    tlvs = parse_tlvs(frame.params)
    ver = find_tlv(tlvs, TLV_VERSION)
    dev = find_tlv(tlvs, TLV_DEVICE_TYPE)
    if not ver or len(ver) < 3:
        raise ValueError("no version TLV in %s" % hexs(frame.raw))
    return "%d.%d.%d" % (ver[0], ver[1], ver[2]), (dev[0] if dev else None)


def decode_work_params(raw15):
    """15 字节 -> OrderedDict(key -> int)。"""
    if len(raw15) != WORK_PARAM_LEN:
        raise ValueError("work param TLV must be %d bytes, got %d: %s" % (WORK_PARAM_LEN, len(raw15), hexs(raw15)))
    return collections.OrderedDict((k, raw15[i]) for i, (k, _) in enumerate(WORK_PARAM_FIELDS))


def encode_work_params(params):
    """OrderedDict -> 15 字节。"""
    return bytes(params[k] & 0xFF for k, _ in WORK_PARAM_FIELDS)


def work_params_from_frame(frame):
    v = find_tlv(parse_tlvs(frame.params), TLV_WORK_PARAM)
    if v is None:
        raise ValueError("no work-param TLV(0x23) in %s" % hexs(frame.raw))
    return decode_work_params(v)


def format_work_params(p):
    lines = []
    for k, desc in WORK_PARAM_FIELDS:
        v = p[k]
        extra = ""
        if k == "mode":
            extra = "  -> " + WORK_MODE_NAMES.get(v, "?")
        elif k == "membank":
            extra = "  -> " + MEMBANK_NAMES.get(v, "?")
        elif k == "interval":
            extra = "  -> %d ms" % (v * 10)
        lines.append("  %-13s = %3d (0x%02X)  %s%s" % (k, v, v, desc, extra))
    lines.append("  设备地址 = 0x%04X   天线标志 = 0x%04X" % ((p["addr_hi"] << 8) | p["addr_lo"], (p["ant_hi"] << 8) | p["ant_lo"]))
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# 串口
# ---------------------------------------------------------------------------

def list_ports():
    return sorted(glob.glob("/dev/cu.*"))


def pick_port(port):
    if port:
        return port
    cands = sorted(set(p for pat in PORT_PATTERNS for p in glob.glob(pat)))
    if len(cands) == 1:
        return cands[0]
    if not cands:
        raise ProbeError("没有找到 /dev/cu.usbserial* 或 /dev/cu.wchusbserial* 设备。\n"
                         "  检查 USB 线和 CH340 驱动，用 `ports` 子命令列出所有串口，再用 -p 指定。")
    raise ProbeError("找到多个候选串口，请用 -p 指定一个：\n  " + "\n  ".join(cands))


def import_serial():
    try:
        import serial  # pyserial
        return serial
    except ImportError:
        raise ProbeError("缺少 pyserial。本机 pyserial 3.5 装在系统 Python 3.9 的用户目录里，请用：\n"
                         "  /usr/bin/python3 %s ...   （不要加 -I）\n"
                         "或 pip3 install pyserial。" % sys.argv[0])


class Reader(object):
    """一个串口上的读写器。所有收到的帧都先过 FrameParser，再按需要筛选。"""

    def __init__(self, port, baud=DEFAULT_BAUD, verbose=False, addr=0):
        serial = import_serial()
        try:
            self.ser = serial.Serial(port, baud, bytesize=8, parity="N", stopbits=1, timeout=0.05)
        except Exception as e:           # serial.SerialException / OSError
            raise ProbeError("打不开串口 %s: %s" % (port, e))
        self.port = port
        self.verbose = verbose
        self.addr = addr
        self.parser = FrameParser()
        self.pending = []                # 已解析但还没被取走的帧

    def close(self):
        self.ser.close()

    def send(self, code, params=b""):
        frame = build_frame(code, params, FT_CMD, self.addr)
        if self.verbose:
            print("  TX> " + hexs(frame))
        self.ser.reset_input_buffer()
        self.parser = FrameParser()
        self.pending = []
        self.ser.write(frame)
        self.ser.flush()
        return frame

    def poll(self):
        """读一次串口，把新帧放进 pending。"""
        data = self.ser.read(4096)
        if data:
            if self.verbose:
                print("  RX< " + hexs(data))
            self.pending.extend(self.parser.feed(data))

    def collect(self, seconds):
        """收集 seconds 内的所有帧。"""
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            self.poll()
        frames, self.pending = self.pending, []
        return frames

    def wait_response(self, code, timeout=1.0):
        """等待帧码为 code 的响应帧；其它帧（如通知）留在 pending。"""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.poll()
            for i, f in enumerate(self.pending):
                if f.frame_type == FT_RSP and f.code == code:
                    del self.pending[i]
                    return f
        raise ProbeError("等待 0x%02X 响应超时(%.1fs)。检查波特率(%d)、接线、设备地址；用 -v 看原始字节。"
                         % (code, timeout, self.ser.baudrate))

    def command(self, code, params=b"", timeout=1.0):
        self.send(code, params)
        return self.wait_response(code, timeout)

    # ---- 高层操作 ----

    def query_version(self):
        return parse_version(self.command(CMD_QUERY_VERSION))

    def query_work_params(self):
        return work_params_from_frame(self.command(CMD_QUERY_WORK_PARAM))

    def set_work_params(self, params):
        f = self.command(CMD_SET_WORK_PARAM, tlv(TLV_WORK_PARAM, encode_work_params(params)))
        st = status_of(f)
        if st != 0:
            raise ProbeError("设置工作参数失败: " + status_text(st))
        return f

    def inventory_once(self, window=1.0):
        """发 0x22，收集 window 秒内的标签。返回 (OrderedDict epc -> {'rssi','count','tag'}, frames)。"""
        self.send(CMD_INVENTORY_ONCE)
        frames = self.collect(window)
        return merge_tags(frames), frames


def merge_tags(frames):
    """把多帧里的标签按 EPC 合并：次数、最强 RSSI。"""
    seen = collections.OrderedDict()
    for f in frames:
        for t in tags_in_frame(f):
            e = seen.get(t.epc)
            if e is None:
                seen[t.epc] = {"rssi": t.rssi, "count": 1, "tag": t}
            else:
                e["count"] += 1
                if t.rssi is not None and (e["rssi"] is None or t.rssi > e["rssi"]):
                    e["rssi"] = t.rssi
    return seen


def format_tags(seen):
    if not seen:
        return "  (没有标签)"
    lines = ["  %-32s %5s %5s" % ("EPC", "RSSI", "次数")]
    for epc, e in seen.items():
        rssi = "-" if e["rssi"] is None else "%d" % e["rssi"]
        extra = ""
        if e["tag"].tid:
            extra = "  TID=" + e["tag"].tid
        lines.append("  %-32s %5s %5d%s" % (epc, rssi, e["count"], extra))
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# 子命令
# ---------------------------------------------------------------------------

def cmd_ports(args):
    ports = list_ports()
    if not ports:
        print("没有 /dev/cu.* 设备")
        return 1
    for p in ports:
        mark = "  <- 候选" if any(fnmatch.fnmatch(p, pat) for pat in PORT_PATTERNS) else ""
        print(p + mark)
    return 0


def open_reader(args):
    return Reader(pick_port(args.port), args.baud, args.verbose)


def cmd_version(args):
    r = open_reader(args)
    try:
        ver, dev = r.query_version()
        print("固件版本: %s   设备类型: %s" % (ver, "?" if dev is None else dev))
    finally:
        r.close()
    return 0


def cmd_params(args):
    r = open_reader(args)
    try:
        p = r.query_work_params()
        print("工作参数 (%s):" % hexs(encode_work_params(p)))
        print(format_work_params(p))
    finally:
        r.close()
    return 0


def _modify_param(args, key, value, label):
    """读回 0x42 -> 改一项 -> 0x41 写回 -> 再读回核对。"""
    r = open_reader(args)
    try:
        p = r.query_work_params()
        old = p[key]
        p[key] = value
        r.set_work_params(p)
        p2 = r.query_work_params()
        ok = p2[key] == value
        print("%s: %d -> %d   %s" % (label, old, p2[key], "OK" if ok else "读回不一致！"))
        if not ok:
            return 1
    finally:
        r.close()
    return 0


def cmd_set_power(args):
    if not 0 <= args.dbm <= 30:
        raise ProbeError("功率范围 0~30 dBm")
    return _modify_param(args, "power", args.dbm, "功率 dBm")


def cmd_set_mode(args):
    mode = {"active": 0, "passive": 1, "trigger": 2}[args.mode]
    return _modify_param(args, "mode", mode, "工作模式(%s)" % args.mode)


def cmd_set_filter(args):
    if not 0 <= args.seconds <= 255:
        raise ProbeError("过滤时间范围 0~255 秒")
    return _modify_param(args, "filter_time", args.seconds, "过滤时间 秒")


def cmd_set_beep(args):
    return _modify_param(args, "beep", 1 if args.state == "on" else 0, "蜂鸣器")


def cmd_once(args):
    r = open_reader(args)
    try:
        seen, frames = r.inventory_once(args.window)
        rsp = [f for f in frames if f.frame_type == FT_RSP and f.code == CMD_INVENTORY_ONCE]
        notes = [f for f in frames if f.frame_type == FT_NOTIFY]
        print("收到 %d 帧 (0x22 响应 %d, 通知 %d)，标签 %d 张:" % (len(frames), len(rsp), len(notes), len(seen)))
        print(format_tags(seen))
    finally:
        r.close()
    return 0


def cmd_watch(args):
    r = open_reader(args)
    prev = set()
    print("每 %.1fs 盘存一次，Ctrl-C 退出" % args.window)
    try:
        while True:
            seen, _ = r.inventory_once(args.window)
            cur = set(seen)
            added, gone = sorted(cur - prev), sorted(prev - cur)
            parts = ["%s" % time.strftime("%H:%M:%S"), "标签 %2d" % len(cur)]
            if added:
                parts.append("+" + " +".join(added))
            if gone:
                parts.append("-" + " -".join(gone))
            print("  ".join(parts))
            sys.stdout.flush()
            prev = cur
    except KeyboardInterrupt:
        print("\n停止")
    finally:
        r.close()
    return 0


def cmd_raw(args):
    data = unhex(" ".join(args.hex))
    if not data:
        raise ProbeError("raw 需要至少一个字节：帧码 [参数...]")
    code, params = data[0], data[1:]
    r = open_reader(args)
    try:
        r.send(code, params)
        frames = r.collect(args.window)
        if not frames:
            print("(%.1fs 内没有收到完整帧)" % args.window)
        for f in frames:
            print("%s  %s" % (hexs(f.raw), describe_frame(f)))
            print("    TLV: " + describe_tlvs(f.params))
    finally:
        r.close()
    return 0


def describe_tlvs(params, depth=1):
    tlvs = parse_tlvs(params)
    if not tlvs:
        return "(无)" if not params else "非TLV " + hexs(params)
    out = []
    for t, v in tlvs:
        if t == TLV_TAG:
            tg = parse_tag(v)
            out.append("0x50 tag EPC=%s RSSI=%s" % (tg.epc, tg.rssi))
        elif t == TLV_STATUS and len(v) == 1:
            out.append("0x07 status " + status_text(v[0]))
        elif t == TLV_VERSION and len(v) == 3:
            out.append("0x20 version %d.%d.%d" % tuple(v))
        else:
            out.append("0x%02X [%s]" % (t, hexs(v)))
    return "; ".join(out)


# ---------------------------------------------------------------------------
# selftest：不需要串口，用真实帧验证
# ---------------------------------------------------------------------------

# 真机 / 文档里的帧
REAL_CMD_VERSION = unhex("52 46 00 00 00 40 00 00 28")
REAL_RSP_VERSION = unhex("52 46 01 00 00 40 00 0E 07 01 00 07 01 00 20 03 05 03 07 21 01 07 AE")
REAL_RSP_PARAMS = unhex("52 46 01 00 00 42 00 14 07 01 00 23 0F 06 1E 03 01 01 00 00 00 00 00 01 00 01 00 01 AB")
DOC_NOTIFY_TAG = unhex("52 46 02 00 00 80 00 19 50 17 01 0C E2 00 00 17 02 17 01 99 23 90 21 7D 05 01 C3 06 04 3D 00 00 00 4C")
DOC_CMD_SET_PARAMS = unhex("52 46 00 00 00 41 00 11 23 0F 05 14 06 01 01 00 00 00 00 00 01 00 01 00 00 C1")
DOC_RSP_STOP = unhex("52 46 01 00 00 23 00 03 07 01 00 39")


def selftest(args):
    failures = []

    def check(name, cond, detail=""):
        print("  [%s] %s%s" % ("OK" if cond else "FAIL", name, ("  " + detail) if detail else ""))
        if not cond:
            failures.append(name)

    print("1. 校验计算")
    check("0x40 命令校验 = 0x28", checksum(REAL_CMD_VERSION[:-1]) == 0x28, "%02X" % checksum(REAL_CMD_VERSION[:-1]))
    for name, raw in (("真机 0x40 响应", REAL_RSP_VERSION), ("真机 0x42 响应", REAL_RSP_PARAMS),
                      ("文档 0x80 通知", DOC_NOTIFY_TAG), ("文档 0x41 命令", DOC_CMD_SET_PARAMS),
                      ("文档 0x23 响应", DOC_RSP_STOP)):
        check(name + " 校验", checksum(raw[:-1]) == raw[-1], "%02X" % raw[-1])

    print("2. 组帧")
    check("build_frame(0x40) == 真机命令", build_frame(CMD_QUERY_VERSION) == REAL_CMD_VERSION, hexs(build_frame(CMD_QUERY_VERSION)))
    for code, expect in ((CMD_START_INVENTORY, 0x47), (CMD_INVENTORY_ONCE, 0x46), (CMD_STOP_INVENTORY, 0x45), (CMD_RESET, 0x58)):
        check("build_frame(0x%02X) 校验 = 0x%02X" % (code, expect), build_frame(code)[-1] == expect)
    doc_params = decode_work_params(DOC_CMD_SET_PARAMS[10:25])
    rebuilt = build_frame(CMD_SET_WORK_PARAM, tlv(TLV_WORK_PARAM, encode_work_params(doc_params)))
    check("0x41 组帧 == 文档示例", rebuilt == DOC_CMD_SET_PARAMS, hexs(rebuilt))

    print("3. 解析版本")
    f = parse_frame(REAL_RSP_VERSION)
    ver, dev = parse_version(f)
    check("帧类型/帧码", f.frame_type == FT_RSP and f.code == CMD_QUERY_VERSION, describe_frame(f))
    check("状态 = 0", status_of(f) == 0, status_text(status_of(f)))
    check("版本 5.3.7 类型 7", (ver, dev) == ("5.3.7", 7), "version=%s type=%s" % (ver, dev))

    print("4. 解析工作参数")
    f = parse_frame(REAL_RSP_PARAMS)
    p = work_params_from_frame(f)
    print(format_work_params(p))
    check("功率 30 / 间隔 3 / 被动 / EPC / 蜂鸣 1 / 天线 1",
          (p["power"], p["interval"], p["mode"], p["membank"], p["beep"], p["ant_lo"]) == (30, 3, 1, 1, 1, 1))
    check("encode(decode(x)) == x", encode_work_params(p) == REAL_RSP_PARAMS[13:28])
    p["power"] = 20
    f41 = build_frame(CMD_SET_WORK_PARAM, tlv(TLV_WORK_PARAM, encode_work_params(p)))
    check("改功率后 0x41 帧可被自己解析", parse_frame(f41).params[2:17] == encode_work_params(p), hexs(f41))

    print("5. 解析文档示例标签通知")
    f = parse_frame(DOC_NOTIFY_TAG)
    tags = tags_in_frame(f)
    check("1 张标签", len(tags) == 1)
    check("EPC / RSSI", tags and tags[0].epc == "E2000017021701992390217D" and tags[0].rssi == 0xC3,
          "EPC=%s RSSI=%s time=%s" % (tags[0].epc, tags[0].rssi, tags[0].time) if tags else "")

    print("6. 自造 3 标签 0x80 通知帧 + 脏数据流式解析")
    epcs = ["E2000017021701992390217D", "E28011700000020F1A2B3C4D", "3000E2806894000040123456"]
    rssis = [0xC3, 0xB0, 0xA5]
    body = b"".join(tlv(TLV_TAG, tlv(TLV_EPC, bytes.fromhex(e)) + tlv(TLV_RSSI, bytes([r]))) for e, r in zip(epcs, rssis))
    multi = build_frame(NOTIFY_TAG, body, FT_NOTIFY)
    print("  " + hexs(multi))
    # 噪声 + 假帧头(长度字段 FF FF) + 坏校验帧 + 真帧，分成小块喂
    bad = bytearray(REAL_RSP_VERSION)
    bad[-1] ^= 0xFF
    stream = b"\x00\x52\x46\xFF\xFF\x00\x00\xFF\xFF\x12" + bytes(bad) + multi + DOC_NOTIFY_TAG + REAL_RSP_VERSION[:5]
    parser = FrameParser()
    got = []
    for i in range(0, len(stream), 7):
        got.extend(parser.feed(stream[i:i + 7]))
    check("脏流里解析出 2 帧", len(got) == 2, "got %d, dropped %d bytes" % (len(got), parser.dropped))
    got.extend(parser.feed(REAL_RSP_VERSION[5:]))
    check("截断帧续喂后补齐 = 3 帧", len(got) == 3 and got[-1].raw == REAL_RSP_VERSION)
    seen = merge_tags(got)
    print(format_tags(seen))
    check("3 张 EPC 合并后 3 张(文档 EPC 重复计数 2)",
          list(seen) == epcs and seen[epcs[0]]["count"] == 2 and seen[epcs[1]]["rssi"] == 0xB0)

    print("7. 0x22 响应帧直接带标签")
    rsp22 = build_frame(CMD_INVENTORY_ONCE, tlv(TLV_STATUS, b"\x00") + body, FT_RSP)
    t22 = tags_in_frame(parse_frame(rsp22))
    check("0x22 响应解析出 3 张", [t.epc for t in t22] == epcs)
    check("命令帧不算标签来源", tags_in_frame(parse_frame(build_frame(NOTIFY_TAG, body, FT_CMD))) == [])

    print("8. 杂项")
    check("unhex 容错", unhex("0x52,0x46 00-00") == b"\x52\x46\x00\x00")
    check("空 TLV 区", parse_tlvs(b"") == [] and parse_tlvs(b"\x07") == [])

    print()
    if failures:
        print("selftest FAILED: %d 项: %s" % (len(failures), ", ".join(failures)))
        return 1
    print("selftest 全部通过")
    return 0


# ---------------------------------------------------------------------------
# 命令行
# ---------------------------------------------------------------------------

def build_argparser():
    ap = argparse.ArgumentParser(
        prog="rf_probe.py",
        description="超频汇 CPH-305F UHF 读写器串口联调工具（115200 8N1）。",
        epilog="示例:  %(prog)s version      %(prog)s -v once      %(prog)s set-power 20      %(prog)s raw 40",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", help="串口设备（默认自动选唯一的 /dev/cu.usbserial* 或 /dev/cu.wchusbserial*）")
    ap.add_argument("-b", "--baud", type=int, default=DEFAULT_BAUD, help="波特率（默认 %(default)s）")
    ap.add_argument("-v", "--verbose", action="store_true", help="打印收发原始十六进制")
    sub = ap.add_subparsers(dest="cmd", metavar="子命令")
    sub.required = True

    sub.add_parser("ports", help="列出 /dev/cu.* 串口").set_defaults(func=cmd_ports)
    sub.add_parser("version", help="0x40 查固件版本和设备类型").set_defaults(func=cmd_version)
    sub.add_parser("params", help="0x42 读工作参数并逐项打印").set_defaults(func=cmd_params)

    s = sub.add_parser("set-power", help="设功率 dBm (0~30)：读回->改->写回->核对")
    s.add_argument("dbm", type=int)
    s.set_defaults(func=cmd_set_power)

    s = sub.add_parser("set-mode", help="设工作模式")
    s.add_argument("mode", choices=["passive", "active", "trigger"])
    s.set_defaults(func=cmd_set_mode)

    s = sub.add_parser("set-filter", help="设标签过滤时间 秒 (0=不过滤)")
    s.add_argument("seconds", type=int)
    s.set_defaults(func=cmd_set_filter)

    s = sub.add_parser("set-beep", help="蜂鸣器开关")
    s.add_argument("state", choices=["on", "off"])
    s.set_defaults(func=cmd_set_beep)

    s = sub.add_parser("once", help="0x22 盘存一次，汇总窗口内所有 EPC")
    s.add_argument("-w", "--window", type=float, default=1.0, help="收集时长 秒（默认 %(default)s）")
    s.set_defaults(func=cmd_once)

    s = sub.add_parser("watch", help="循环盘存，打印新增/消失的 EPC，Ctrl-C 退出")
    s.add_argument("-w", "--window", type=float, default=1.0, help="每轮收集时长 秒（默认 %(default)s）")
    s.set_defaults(func=cmd_watch)

    s = sub.add_parser("raw", help="发任意帧：raw 帧码 [参数字节...]（十六进制，自动补头和校验）")
    s.add_argument("hex", nargs="+", help="例: raw 42   或  raw 41 23 0F 06 1E 03 01 01 00 00 00 00 00 01 00 01 00 01")
    s.add_argument("-w", "--window", type=float, default=1.0, help="收集应答时长 秒（默认 %(default)s）")
    s.set_defaults(func=cmd_raw)

    sub.add_parser("selftest", help="离线自检：用真实帧验证校验与解析（不需要串口）").set_defaults(func=selftest)
    return ap


def main(argv=None):
    args = build_argparser().parse_args(argv)
    try:
        return args.func(args) or 0
    except ProbeError as e:
        print("错误: %s" % e, file=sys.stderr)
        return 2
    except KeyboardInterrupt:
        print("\n中断", file=sys.stderr)
        return 130


if __name__ == "__main__":
    sys.exit(main())
