# -*- coding: utf-8 -*-
"""
X1 Bridge Tool — ESP32-C3 X1 마우스 중계기 관리 도구

터미널 없이 설치·상태 확인·마우스 교체를 끝내기 위한 GUI 다.
브라우저 플래셔(esptool-js)의 콘솔은 출력 전용이라 'u'(마우스 기억 삭제) 같은
명령을 보낼 수 없었다. 이 도구는 같은 포트로 읽기와 쓰기를 모두 한다.

플래싱은 Espressif 공식 esptool 을 그대로 쓴다. 다시 구현하지 않는다.
"""

import os
import queue
import re
import sys
import threading
import time
from datetime import datetime

import tkinter as tk
from tkinter import filedialog, messagebox, ttk

import serial
import serial.tools.list_ports

APP_NAME = "X1 Bridge Tool"
APP_VER = "1.0.0"

ESP_VID = 0x303A          # Espressif
ESP_PID_USB_JTAG = 0x1001

CONSOLE_BAUD = 115200
FLASH_BAUD = 921600
FLASH_ADDR = "0x0"


def resource_path(rel):
    """PyInstaller 로 묶였을 때와 소스로 돌릴 때 모두에서 동작하는 경로."""
    base = getattr(sys, "_MEIPASS", os.path.dirname(os.path.abspath(__file__)))
    return os.path.join(base, rel)


def bundled_firmware():
    p = resource_path(os.path.join("firmware", "x1bridge-merged.bin"))
    return p if os.path.exists(p) else None


# ---------------------------------------------------------------- 상태 파싱

class BridgeState:
    """로그 줄에서 중계기 상태를 뽑아낸다. 사용자가 's' 를 치지 않아도 보이게."""

    def __init__(self):
        self.reset()

    def reset(self):
        self.fw = "-"
        self.mouse = "-"
        self.tv_conn = None
        self.tv_sub = None
        self.subscribed = None
        self.rx = 0
        self.fwd = 0
        self.uptime = 0
        self.peer = "-"
        self.last_error = "-"

    # 정규식은 펌웨어의 로그 형식에 맞춘다. 형식이 바뀌면 여기만 고친다.
    RE_BOOT = re.compile(r"boot (x1bridge [\d.]+)")
    RE_STATE = re.compile(r"state \S+ -> (\S+)")
    RE_SUB = re.compile(r"running subscribed=(\d+)/(\d+)")
    RE_HB = re.compile(
        r"heartbeat up=(\d+)s .*?tv=(\d)/(\d) mouse=(\S+) rx=(\d+) fwd=(\d+)")
    RE_PEER = re.compile(r"mouse peer 기록 ([0-9a-f:]{17})")
    RE_ERR = re.compile(r"ERROR\s*\|\s*\S+\s*\|\s*\S+\s*\|\s*(.+)")

    def feed(self, line):
        m = self.RE_BOOT.search(line)
        if m:
            self.reset()
            self.fw = m.group(1)
        m = self.RE_STATE.search(line)
        if m:
            self.mouse = m.group(1)
        m = self.RE_SUB.search(line)
        if m:
            self.subscribed = (int(m.group(1)), int(m.group(2)))
        m = self.RE_HB.search(line)
        if m:
            self.uptime = int(m.group(1))
            self.tv_conn = m.group(2) == "1"
            self.tv_sub = m.group(3) == "1"
            self.mouse = m.group(4)
            self.rx = int(m.group(5))
            self.fwd = int(m.group(6))
        m = self.RE_PEER.search(line)
        if m:
            self.peer = m.group(1)
        m = self.RE_ERR.search(line)
        if m:
            self.last_error = m.group(1).strip()[:90]

    def summary(self):
        if self.tv_conn is None:
            tv = "확인 중"
        elif self.tv_conn and self.tv_sub:
            tv = "연결됨"
        elif self.tv_conn:
            tv = "연결됐으나 구독 안 됨"
        else:
            tv = "대기 중"
        mouse_ko = {
            "running": "중계 중", "scan": "마우스 찾는 중",
            "connecting": "연결 중", "encrypting": "암호화 중",
            "disc.svc": "서비스 탐색", "disc.chr": "특성 탐색",
            "disc.dsc": "디스크립터 탐색", "read.ref": "리포트 식별",
            "read.map": "레이아웃 읽는 중", "set.proto": "모드 설정",
            "subscribe": "구독 중", "idle": "대기",
        }.get(self.mouse, self.mouse)
        sub = ""
        if self.subscribed:
            sub = "  구독 %d/%d" % self.subscribed
        return tv, mouse_ko + sub


# ---------------------------------------------------------------- 시리얼

class SerialReader(threading.Thread):
    def __init__(self, port, out_q):
        super().__init__(daemon=True)
        self.port = port
        self.out_q = out_q
        self.ser = None
        self._stop = threading.Event()

    def run(self):
        try:
            self.ser = serial.Serial(self.port, CONSOLE_BAUD, timeout=0.2)
        except Exception as e:
            self.out_q.put(("error", "포트를 열지 못했습니다: %s" % e))
            return
        self.out_q.put(("opened", self.port))
        buf = b""
        while not self._stop.is_set():
            try:
                data = self.ser.read(4096)
            except Exception as e:
                self.out_q.put(("error", "읽기 중단: %s" % e))
                break
            if data:
                buf += data
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    self.out_q.put(("line",
                                    raw.decode("utf-8", "replace").rstrip("\r")))
        try:
            if self.ser:
                self.ser.close()
        except Exception:
            pass
        self.out_q.put(("closed", self.port))

    def send(self, ch):
        if self.ser and self.ser.is_open:
            try:
                self.ser.write(ch.encode())
                return True
            except Exception as e:
                self.out_q.put(("error", "쓰기 실패: %s" % e))
        return False

    def stop(self):
        self._stop.set()


# ---------------------------------------------------------------- esptool

class EsptoolRunner(threading.Thread):
    """esptool 을 같은 프로세스에서 돌리고 출력을 큐로 넘긴다."""

    def __init__(self, argv, out_q, tag):
        super().__init__(daemon=True)
        self.argv = argv
        self.out_q = out_q
        self.tag = tag

    def run(self):
        class Tee:
            def __init__(self, q):
                self.q = q
                self.buf = ""

            def write(self, s):
                self.buf += s
                while "\n" in self.buf:
                    line, self.buf = self.buf.split("\n", 1)
                    self.q.put(("tool", line.rstrip("\r")))
                # 진행률은 줄바꿈 없이 \r 로만 온다
                if self.buf.endswith("\r") or len(self.buf) > 120:
                    self.q.put(("tool", self.buf.strip()))
                    self.buf = ""

            def flush(self):
                pass

        old_out, old_err = sys.stdout, sys.stderr
        tee = Tee(self.out_q)
        sys.stdout = sys.stderr = tee
        ok = False
        try:
            import esptool
            esptool.main(self.argv)
            ok = True
        except SystemExit as e:
            ok = (e.code in (0, None))
        except Exception as e:
            self.out_q.put(("tool", "오류: %s" % e))
        finally:
            sys.stdout, sys.stderr = old_out, old_err
        self.out_q.put(("tool_done", (self.tag, ok)))


# ---------------------------------------------------------------- GUI

class App(tk.Tk):
    def __init__(self):
        super().__init__()
        self.title("%s %s" % (APP_NAME, APP_VER))
        self.geometry("980x680")
        self.minsize(820, 560)

        self.q = queue.Queue()
        self.reader = None
        self.busy = False
        self.state_parser = BridgeState()
        self.autoscroll = tk.BooleanVar(value=True)
        self.fw_path = tk.StringVar(value=bundled_firmware() or "")

        self._build()
        self.refresh_ports()
        self.after(60, self._pump)
        self.protocol("WM_DELETE_WINDOW", self._on_close)

    # ---------- 화면

    def _build(self):
        pad = dict(padx=6, pady=4)

        top = ttk.Frame(self)
        top.pack(fill="x", **pad)
        ttk.Label(top, text="포트").pack(side="left")
        self.cb_port = ttk.Combobox(top, width=42, state="readonly")
        self.cb_port.pack(side="left", padx=6)
        ttk.Button(top, text="새로고침", command=self.refresh_ports).pack(side="left")
        self.btn_conn = ttk.Button(top, text="연결", command=self.toggle_conn)
        self.btn_conn.pack(side="left", padx=6)

        st = ttk.LabelFrame(self, text="중계기 상태")
        st.pack(fill="x", **pad)
        self.lbl_fw = ttk.Label(st, text="펌웨어 —")
        self.lbl_fw.grid(row=0, column=0, sticky="w", padx=8, pady=2)
        self.lbl_tv = ttk.Label(st, text="애플TV —")
        self.lbl_tv.grid(row=0, column=1, sticky="w", padx=8, pady=2)
        self.lbl_mouse = ttk.Label(st, text="마우스 —")
        self.lbl_mouse.grid(row=0, column=2, sticky="w", padx=8, pady=2)
        self.lbl_cnt = ttk.Label(st, text="리포트 —")
        self.lbl_cnt.grid(row=1, column=0, sticky="w", padx=8, pady=2)
        self.lbl_peer = ttk.Label(st, text="기억한 마우스 —")
        self.lbl_peer.grid(row=1, column=1, columnspan=2, sticky="w", padx=8, pady=2)
        self.lbl_err = ttk.Label(st, text="최근 오류 —", foreground="#aa0000")
        self.lbl_err.grid(row=2, column=0, columnspan=3, sticky="w", padx=8, pady=2)

        mid = ttk.Frame(self)
        mid.pack(fill="both", expand=True, **pad)

        side = ttk.Frame(mid)
        side.pack(side="right", fill="y", padx=(8, 0))

        g1 = ttk.LabelFrame(side, text="펌웨어")
        g1.pack(fill="x", pady=(0, 8))
        self.btn_flash = ttk.Button(g1, text="펌웨어 설치", command=self.do_flash)
        self.btn_flash.pack(fill="x", padx=8, pady=(8, 2))
        ttk.Button(g1, text="다른 .bin 고르기…",
                   command=self.pick_fw).pack(fill="x", padx=8, pady=2)
        self.lbl_fwfile = ttk.Label(g1, text="", wraplength=190,
                                    foreground="#555555")
        self.lbl_fwfile.pack(fill="x", padx=8, pady=(0, 8))

        g2 = ttk.LabelFrame(side, text="마우스")
        g2.pack(fill="x", pady=(0, 8))
        ttk.Button(g2, text="다른 마우스 연결",
                   command=self.do_change_mouse).pack(fill="x", padx=8, pady=(8, 2))
        ttk.Button(g2, text="페어링 창 열기 (120초)",
                   command=lambda: self.send_cmd("m", "페어링 창을 엽니다")
                   ).pack(fill="x", padx=8, pady=2)
        ttk.Button(g2, text="버튼·휠 중계 켜기/끄기",
                   command=lambda: self.send_cmd("b", "버튼·휠 중계를 전환합니다")
                   ).pack(fill="x", padx=8, pady=(2, 8))

        g3 = ttk.LabelFrame(side, text="중계기")
        g3.pack(fill="x", pady=(0, 8))
        ttk.Button(g3, text="상태 보기",
                   command=lambda: self.send_cmd("s", None)
                   ).pack(fill="x", padx=8, pady=(8, 2))
        ttk.Button(g3, text="LED 모드 전환",
                   command=lambda: self.send_cmd("l", "LED 모드를 전환합니다")
                   ).pack(fill="x", padx=8, pady=2)
        ttk.Button(g3, text="로그 상세도 올리기",
                   command=lambda: self.send_cmd("+", None)
                   ).pack(fill="x", padx=8, pady=2)
        ttk.Button(g3, text="재부팅",
                   command=lambda: self.send_cmd("R", "중계기를 재부팅합니다")
                   ).pack(fill="x", padx=8, pady=(2, 8))

        g4 = ttk.LabelFrame(side, text="초기화")
        g4.pack(fill="x")
        self.btn_erase = ttk.Button(g4, text="플래시 전체 지우기",
                                    command=self.do_erase)
        self.btn_erase.pack(fill="x", padx=8, pady=8)

        logf = ttk.LabelFrame(mid, text="로그")
        logf.pack(side="left", fill="both", expand=True)
        self.txt = tk.Text(logf, wrap="none", height=10, bg="#111318",
                           fg="#cfd6e4", insertbackground="#cfd6e4",
                           font=self._mono(), borderwidth=0)
        ysb = ttk.Scrollbar(logf, orient="vertical", command=self.txt.yview)
        self.txt.configure(yscrollcommand=ysb.set)
        ysb.pack(side="right", fill="y")
        self.txt.pack(side="left", fill="both", expand=True)
        self.txt.tag_config("err", foreground="#ff8080")
        self.txt.tag_config("warn", foreground="#ffd27f")
        self.txt.tag_config("tool", foreground="#8fd3ff")
        self.txt.tag_config("app", foreground="#9ae6a0")

        bot = ttk.Frame(self)
        bot.pack(fill="x", **pad)
        ttk.Checkbutton(bot, text="자동 스크롤",
                        variable=self.autoscroll).pack(side="left")
        ttk.Button(bot, text="로그 저장…",
                   command=self.save_log).pack(side="left", padx=6)
        ttk.Button(bot, text="로그 지우기",
                   command=lambda: self.txt.delete("1.0", "end")
                   ).pack(side="left")
        self.lbl_status = ttk.Label(bot, text="연결되지 않음")
        self.lbl_status.pack(side="right")

        self._update_fwlabel()

    def _mono(self):
        for f in ("Menlo", "Consolas", "DejaVu Sans Mono", "Courier"):
            try:
                return (f, 11)
            except Exception:
                pass
        return ("Courier", 11)

    # ---------- 포트

    def refresh_ports(self):
        ports = []
        for p in serial.tools.list_ports.comports():
            label = p.device
            if p.vid == ESP_VID:
                label += "   ← ESP32 (권장)"
            elif p.description and p.description != "n/a":
                label += "   %s" % p.description
            ports.append((p, label))
        # ESP32 를 먼저 보여 준다
        ports.sort(key=lambda t: 0 if t[0].vid == ESP_VID else 1)
        self._ports = [p.device for p, _ in ports]
        self.cb_port["values"] = [lbl for _, lbl in ports]
        if self._ports:
            self.cb_port.current(0)
        self.log("포트 %d개를 찾았습니다." % len(self._ports), "app")

    def selected_port(self):
        i = self.cb_port.current()
        if i < 0 or i >= len(self._ports):
            return None
        return self._ports[i]

    # ---------- 연결

    def toggle_conn(self):
        if self.reader:
            self.disconnect()
        else:
            self.connect()

    def connect(self):
        port = self.selected_port()
        if not port:
            messagebox.showwarning(APP_NAME, "포트를 먼저 고르십시오.")
            return
        self.state_parser.reset()
        self.reader = SerialReader(port, self.q)
        self.reader.start()
        self.btn_conn.config(text="연결 해제")

    def disconnect(self):
        if self.reader:
            self.reader.stop()
            self.reader.join(timeout=1.5)
            self.reader = None
        self.btn_conn.config(text="연결")
        self.lbl_status.config(text="연결되지 않음")

    # ---------- 명령

    def send_cmd(self, ch, note):
        if self.busy:
            return
        if not self.reader:
            messagebox.showinfo(APP_NAME, "먼저 중계기에 연결하십시오.")
            return
        if note:
            self.log("▶ %s" % note, "app")
        self.reader.send(ch)

    def do_change_mouse(self):
        if not self.reader:
            messagebox.showinfo(APP_NAME, "먼저 중계기에 연결하십시오.")
            return
        ok = messagebox.askyesno(
            APP_NAME,
            "기억하고 있는 마우스를 지우고 새 마우스를 받습니다.\n\n"
            "확인을 누른 뒤 새 마우스를 페어링 모드로 넣으십시오.\n"
            "(대부분 바닥 버튼을 5초 길게 누릅니다)\n\n"
            "창은 120초 동안 열립니다.")
        if not ok:
            return
        self.log("▶ 저장된 마우스를 지우고 페어링 창을 엽니다", "app")
        self.reader.send("u")

    # ---------- 펌웨어

    def pick_fw(self):
        p = filedialog.askopenfilename(
            title="펌웨어 .bin 고르기",
            filetypes=[("펌웨어 이미지", "*.bin"), ("모든 파일", "*.*")])
        if p:
            self.fw_path.set(p)
            self._update_fwlabel()

    def _update_fwlabel(self):
        p = self.fw_path.get()
        if not p:
            self.lbl_fwfile.config(text="내장 펌웨어 없음 — 파일을 고르십시오")
        elif p == (bundled_firmware() or ""):
            self.lbl_fwfile.config(text="내장 펌웨어 사용")
        else:
            self.lbl_fwfile.config(text=os.path.basename(p))

    def do_flash(self):
        port = self.selected_port()
        fw = self.fw_path.get()
        if not port:
            messagebox.showwarning(APP_NAME, "포트를 먼저 고르십시오.")
            return
        if not fw or not os.path.exists(fw):
            messagebox.showwarning(APP_NAME, "펌웨어 .bin 을 고르십시오.")
            return
        if not messagebox.askyesno(
                APP_NAME,
                "중계기에 펌웨어를 설치합니다.\n\n"
                "%s\n\n"
                "기억한 마우스와 설정은 지워지지 않습니다.\n"
                "진행할까요?" % os.path.basename(fw)):
            return
        self._run_esptool(
            ["--chip", "esp32c3", "--port", port, "--baud", str(FLASH_BAUD),
             "--before", "default_reset", "--after", "hard_reset",
             "write_flash", "--flash_mode", "dio", "--flash_size", "4MB",
             FLASH_ADDR, fw],
            "flash", "펌웨어를 설치하는 중입니다…")

    def do_erase(self):
        port = self.selected_port()
        if not port:
            messagebox.showwarning(APP_NAME, "포트를 먼저 고르십시오.")
            return
        if not messagebox.askyesno(
                APP_NAME,
                "플래시를 전부 지웁니다.\n\n"
                "펌웨어, 기억한 마우스, LED 설정이 모두 사라집니다.\n"
                "지운 뒤에는 펌웨어를 다시 설치해야 동작합니다.\n\n"
                "정말 진행할까요?", icon="warning"):
            return
        self._run_esptool(
            ["--chip", "esp32c3", "--port", port, "--baud", str(FLASH_BAUD),
             "--before", "default_reset", "--after", "no_reset", "erase_flash"],
            "erase", "플래시를 지우는 중입니다…")

    def _run_esptool(self, argv, tag, note):
        was_connected = self.reader is not None
        self._resume_after = was_connected
        if was_connected:
            self.log("포트를 잠시 놓습니다 (설치 중에는 로그가 멈춥니다)", "app")
            self.disconnect()
            time.sleep(0.4)
        self.busy = True
        self.btn_flash.config(state="disabled")
        self.btn_erase.config(state="disabled")
        self.btn_conn.config(state="disabled")
        self.lbl_status.config(text=note)
        self.log("▶ %s" % note, "app")
        EsptoolRunner(argv, self.q, tag).start()

    def _tool_done(self, tag, ok):
        self.busy = False
        self.btn_flash.config(state="normal")
        self.btn_erase.config(state="normal")
        self.btn_conn.config(state="normal")
        if ok:
            self.log("완료되었습니다.", "app")
            self.lbl_status.config(text="완료")
            if tag == "flash":
                messagebox.showinfo(
                    APP_NAME,
                    "설치가 끝났습니다.\n\n"
                    "USB를 뽑았다 다시 꽂은 뒤 '연결'을 누르면\n"
                    "새 펌웨어의 로그가 보입니다.")
        else:
            self.lbl_status.config(text="실패")
            self.log("실패했습니다.", "err")
            messagebox.showerror(
                APP_NAME,
                "작업이 실패했습니다.\n\n"
                "이 보드는 USB가 칩에 직접 붙어 있어 자동 리셋이 안 될 때가 있습니다.\n"
                "보드의 BOOT 버튼을 누른 채로 USB를 꽂고, 꽂은 뒤 버튼을 떼고\n"
                "다시 시도해 보십시오.\n\n"
                "그래도 안 되면 포트가 맞는지, 다른 프로그램이 그 포트를\n"
                "쓰고 있지 않은지 확인하십시오.")
        if getattr(self, "_resume_after", False):
            self._resume_after = False
            self.after(800, self.connect)

    # ---------- 로그

    def log(self, line, tag=None):
        self.txt.insert("end", line + "\n", tag or ())
        if self.autoscroll.get():
            self.txt.see("end")
        # 너무 길어지면 앞을 버린다 (메모리 보호)
        if int(self.txt.index("end-1c").split(".")[0]) > 5000:
            self.txt.delete("1.0", "1000.0")

    def save_log(self):
        p = filedialog.asksaveasfilename(
            title="로그 저장",
            defaultextension=".log",
            initialfile="x1bridge-%s.log" % datetime.now().strftime("%Y%m%d-%H%M"),
            filetypes=[("로그 파일", "*.log"), ("모든 파일", "*.*")])
        if not p:
            return
        try:
            with open(p, "w", encoding="utf-8") as f:
                f.write(self.txt.get("1.0", "end"))
            self.log("로그를 저장했습니다: %s" % p, "app")
        except Exception as e:
            messagebox.showerror(APP_NAME, "저장하지 못했습니다: %s" % e)

    # ---------- 큐 펌프

    def _pump(self):
        try:
            while True:
                kind, payload = self.q.get_nowait()
                if kind == "line":
                    tag = None
                    if "ERROR" in payload:
                        tag = "err"
                    elif "WARN" in payload:
                        tag = "warn"
                    self.log(payload, tag)
                    self.state_parser.feed(payload)
                    self._refresh_state()
                elif kind == "tool":
                    if payload.strip():
                        self.log(payload, "tool")
                elif kind == "tool_done":
                    self._tool_done(*payload)
                elif kind == "opened":
                    self.lbl_status.config(text="연결됨 — %s" % payload)
                    self.log("연결되었습니다: %s" % payload, "app")
                    self.log("로그가 안 보이면 보드의 RESET 버튼을 한 번 누르십시오.",
                             "app")
                elif kind == "closed":
                    self.lbl_status.config(text="연결되지 않음")
                elif kind == "error":
                    self.log(payload, "err")
                    self.lbl_status.config(text="오류")
                    if self.reader:
                        self.disconnect()
        except queue.Empty:
            pass
        self.after(60, self._pump)

    def _refresh_state(self):
        s = self.state_parser
        tv, mouse = s.summary()
        self.lbl_fw.config(text="펌웨어 %s   동작 %d초" % (s.fw, s.uptime))
        self.lbl_tv.config(text="애플TV %s" % tv)
        self.lbl_mouse.config(text="마우스 %s" % mouse)
        self.lbl_cnt.config(text="리포트 수신 %d / 전달 %d" % (s.rx, s.fwd))
        self.lbl_peer.config(text="기억한 마우스 %s" % s.peer)
        self.lbl_err.config(text="최근 오류 %s" % s.last_error)

    def _on_close(self):
        if self.busy:
            if not messagebox.askyesno(APP_NAME,
                                       "작업이 진행 중입니다. 정말 닫을까요?"):
                return
        self.disconnect()
        self.destroy()


if __name__ == "__main__":
    App().mainloop()
