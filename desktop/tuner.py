"""BLMusic USB CDC 调音台。仅点击连接才会打开端口。"""
import queue
import re
import sys
import threading
import time
import tkinter as tk
from tkinter import messagebox, ttk

import serial
from serial.tools import list_ports

PAPER, INK, DIM, WHITE = '#edf2f5', '#142d3d', '#526a7d', '#ffffff'
TEAL, MINT, RED, FAINT = '#006d65', '#9bf2d8', '#af3542', '#dce7ed'
FIELDS = {'vol': (-80, 0), 'xo': (40, 250), 'main': (-30, 0), 'sub': (-30, 0),
          'gain': (-15, 0), 'sgain': (-15, 0)}
FLAGS = ('mute', 'mmute', 'smute', 'hp', 'inv')
USB_ID = (0x303A, 0x4011)
ANSI = re.compile(r'\x1b\[[0-9;]*[A-Za-z]')


def parse_status(line):
    if not line.startswith('ready='):
        return None
    values = dict(word.split('=', 1) for word in line.split() if '=' in word)
    try:
        for key, (low, high) in FIELDS.items():
            if not low <= int(values[key]) <= high:
                return None
        for key in (*FLAGS, 'ready', 'stream'):
            if values[key] not in ('0', '1'):
                return None
        int(values['hz'])
        float(values['usbvol'])
        return values
    except (KeyError, ValueError):
        return None


def exchange(port, request, cancel):
    """One outstanding request. Ignore boot logs, echo and unrelated lines."""
    port.write((request + '\n').encode('ascii'))
    until = time.monotonic() + 1.8
    buffer = bytearray()
    while not cancel.is_set() and time.monotonic() < until:
        buffer.extend(port.read(min(4096, port.in_waiting or 1)))
        while b'\n' in buffer:
            row, _, buffer = buffer.partition(b'\n')
            reply = ANSI.sub('', row.decode('ascii', 'ignore')).strip()
            if reply.startswith(('ERR ', 'ESP_ERR_', 'ESP_FAIL')):
                raise ValueError(reply)
            if request == 'status':
                if parse_status(reply):
                    return reply
            elif request == 'regs':
                if reply.startswith('60:') and '61:' in reply:
                    return reply
            elif reply.startswith('OK'):
                return reply
        if len(buffer) > 4096:
            buffer.clear()
    raise TimeoutError('设备未回复，请检查 USB 连接和固件版本')


class Session(threading.Thread):
    def __init__(self, device):
        super().__init__(daemon=True)
        self.device = device
        self.stop_event = threading.Event()
        self.requests = queue.Queue()
        self.replies = queue.Queue()

    def run(self):
        try:
            with serial.Serial(port=None, baudrate=115200, timeout=0.06, write_timeout=1) as port:
                port.port = self.device
                port.rts = False
                port.dtr = True
                port.open()
                port.reset_input_buffer()
                request = 'status'
                while not self.stop_event.is_set():
                    try:
                        reply = exchange(port, request, self.stop_event)
                        self.replies.put((request, reply))
                    except ValueError as exc:
                        self.replies.put(('error', str(exc)))
                        if request == 'status':
                            raise OSError('状态读取失败：' + str(exc))
                    try:
                        request = self.requests.get(timeout=1.5 if request == 'status' else 0.15)
                    except queue.Empty:
                        request = 'status'
        except (OSError, serial.SerialException) as exc:
            self.replies.put(('closed', str(exc)))


def font(size=13, weight='normal'):
    return ('Microsoft YaHei UI', -size, weight)


def label(parent, text, size=13, color=INK, weight='normal', **kw):
    return tk.Label(parent, text=text, font=font(size, weight), fg=color,
                    bg=parent['bg'], anchor='w', **kw)


def button(parent, text, action, bg=FAINT, fg=INK):
    return tk.Button(parent, text=text, command=action, bg=bg, fg=fg,
                     activebackground='#b9dcd8', activeforeground=INK,
                     disabledforeground='#8b9ead', relief='flat', bd=0,
                     font=font(13, 'bold'), cursor='hand2', padx=12, pady=6)


class Tuner:
    def __init__(self, root, testing=False):
        self.root = root
        root.title('BLMusic   /   USB 调音台')
        root.configure(bg=PAPER)
        root.minsize(780, 570)
        self.session = None
        self.pending = {}
        self.values, self.controls = {}, []
        self.dragging = None
        self.ports = {}
        self.live = False
        self.testing = testing
        root.protocol('WM_DELETE_WINDOW', self.close)
        top = tk.Frame(root, bg=INK, padx=22, pady=15)
        top.pack(fill='x')
        label(top, 'BLMusic', 23, WHITE, 'bold').pack(side='left')
        label(top, '    USB  /  2.1 调音台', 14, MINT).pack(side='left')
        self.connect = button(top, '连接', self.toggle, MINT)
        self.connect.pack(side='right')
        self.scan = button(top, '刷新', self.refresh, '#274458', WHITE)
        self.scan.pack(side='right', padx=8)
        self.device = ttk.Combobox(top, state='readonly', width=22, font=font())
        self.device.pack(side='right', ipady=3)

        body = tk.Frame(root, bg=PAPER, padx=20, pady=10)
        body.pack(fill='both', expand=True)
        self.state = label(body, '等待连接', 14, TEAL, 'bold')
        self.state.pack(fill='x', pady=(0, 10))
        grid = tk.Frame(body, bg=PAPER)
        grid.pack(fill='both', expand=True)
        for col in (0, 1):
            grid.columnconfigure(col, weight=1, uniform='c')
        for row in (0, 1):
            grid.rowconfigure(row, weight=1)
        for col, row, name, sliders, toggles in [
            (0, 0, '总输出', [('vol', '数字音量')], [('mute', '全部静音')]),
            (1, 0, '分频', [('xo', '分频点')], [('hp', '主声道高通'), ('inv', '低音反相')]),
            (0, 1, '主声道   /   L + R', [('main', '音量微调'), ('gain', '模拟增益')], [('mmute', '主声道静音')]),
            (1, 1, '低音   /   SUB', [('sub', '音量微调'), ('sgain', '模拟增益')], [('smute', '低音静音')]),
        ]:
            card = tk.Frame(grid, bg=WHITE, padx=16, pady=11)
            card.grid(column=col, row=row, sticky='nsew', padx=(0, 6) if not col else (6, 0), pady=(0, 11))
            label(card, name, 16, INK, 'bold').pack(fill='x')
            for key, desc in sliders:
                self.slider(card, key, desc)
            rowbox = tk.Frame(card, bg=WHITE)
            rowbox.pack(side='bottom', fill='x', pady=(6, 0))
            for key, name in toggles:
                var = self.values[key] = tk.IntVar()
                check = tk.Checkbutton(rowbox, text=name, variable=var, bg=WHITE, fg=TEAL,
                                       activebackground=WHITE, selectcolor=WHITE, font=font(13, 'bold'),
                                       command=lambda k=key: self.submit(k), cursor='hand2')
                check.pack(side='left', padx=(0, 10))
                self.controls.append(check)

        bar = tk.Frame(body, bg=PAPER)
        bar.pack(fill='x', pady=3)
        for name, key in [('读取状态', 'status'), ('寄存器', 'regs'), ('重启音频', 'retry'),
                          ('恢复默认', 'defaults'), ('保存到设备', 'save')]:
            b = button(bar, name, lambda k=key: self.send(k), TEAL if key == 'save' else FAINT,
                       WHITE if key == 'save' else INK)
            b.pack(side='right' if key == 'save' else 'left', padx=(0, 6))
            self.controls.append(b)
        self.note = label(body, '选择 USB CDC 端口后点击连接。调整立即生效，保存后断电保留。', color=DIM)
        self.note.pack(fill='x', pady=(8, 0))
        self.set_live(False)
        if not testing:
            self.refresh()
        self.poll()

    def slider(self, parent, key, desc):
        line = tk.Frame(parent, bg=WHITE)
        line.pack(fill='x', expand=True, pady=(4, 0))
        label(line, desc, color=DIM).pack(side='left')
        low, high = FIELDS[key]
        var = self.values[key] = tk.IntVar(value=low)
        value = label(line, '—', 14, TEAL, 'bold', width=8)
        value.configure(anchor='e')
        value.pack(side='right')
        unit = 'Hz' if key == 'xo' else 'dB'
        var.trace_add('write', lambda *_: value.configure(text=f'{var.get()} {unit}' if self.live else '—'))
        scale = tk.Scale(line, from_=low, to=high, variable=var, showvalue=False, orient='horizontal',
                         bg=WHITE, troughcolor=FAINT, activebackground=TEAL, sliderrelief='flat',
                         relief='flat', highlightthickness=0, bd=1, width=15, sliderlength=18,
                         cursor='hand2', length=100)
        scale.configure(bg='#50ae9e', highlightbackground=WHITE)
        scale.pack(side='left', fill='x', expand=True, padx=(10, 0), pady=8)
        scale.bind('<ButtonPress-1>', lambda _: setattr(self, 'dragging', key) if self.live else None)
        scale.bind('<ButtonRelease-1>', lambda _: self.submit(key))
        scale.bind('<KeyRelease>', lambda ev: self.submit(key) if ev.keysym in ('Left','Right','Up','Down','Home','End') else None)
        self.controls.append(scale)

    def set_live(self, live):
        self.live = live
        for item in self.controls:
            item.configure(state='normal' if live else 'disabled')
        if not live:
            for key, var in self.values.items():
                var.set(FIELDS[key][0] if key in FIELDS else 0)

    def refresh(self):
        devices = list(list_ports.comports())
        self.ports = {f'{p.device}  ·  {"BLMusic USB" if (p.vid, p.pid) == USB_ID else p.description[:17]}': p.device
                      for p in sorted(devices, key=lambda p: (p.vid, p.pid) != USB_ID)}
        self.device.configure(values=list(self.ports))
        found = any((p.vid, p.pid) == USB_ID for p in devices)
        self.device.set(next(iter(self.ports)) if found else '')
        self.state.configure(text='已发现 USB 设备，点击连接' if found else '未发现 303A:4011，请检查 USB 线或手动选端口')

    def toggle(self):
        if self.session:
            self.disconnect('已断开连接')
        elif self.device.get() in self.ports:
            self.session = Session(self.ports[self.device.get()])
            self.session.start()
            self.device.configure(state='disabled')
            self.scan.configure(state='disabled')
            self.connect.configure(text='断开')
            self.state.configure(text='正在读取设备状态…', fg=TEAL)
            self.notify('正在连接 USB CDC…')
        else:
            self.notify('请先选择串口', True)

    def disconnect(self, reason, error=False):
        if self.session:
            self.session.stop_event.set()
            self.session = None
        self.pending.clear()
        self.dragging = None
        self.device.configure(state='readonly')
        self.scan.configure(state='normal')
        self.connect.configure(text='连接')
        self.state.configure(text='未连接', fg=DIM)
        self.set_live(False)
        self.notify(reason, error)

    def close(self):
        self.disconnect('')
        self.root.destroy()

    def notify(self, msg, error=False):
        self.note.configure(text=msg[:88], fg=RED if error else DIM)

    def submit(self, key):
        self.dragging = None
        if self.live:
            self.pending[key] = self.values[key].get()
            self.send(f'{key} {self.pending[key]}')

    def send(self, request):
        if not self.live or not self.session:
            return
        if request == 'defaults' and not messagebox.askyesno('恢复默认', '立即恢复默认值，可能改变音量。继续吗？'):
            return
        self.session.requests.put(request)
        self.notify('正在发送…')

    def update_status(self, reply):
        data = parse_status(reply)
        if not data:
            return
        if not self.live:
            self.set_live(True)
            self.notify('已连接。松开滑块生效，点击“保存到设备”后断电保留。')
        for key, var in self.values.items():
            if key not in self.pending and key != self.dragging:
                var.set(int(data[key]))
        ok = data['ready'] == '1'
        amp = '功放就绪' if ok else '功放未就绪：' + data.get('error', '')
        stream = '播放中' if data['stream'] == '1' else '空闲'
        muted = '（已静音）' if data.get('usbmute') == '1' else ''
        gaps = data.get('gap', '—')
        self.state.configure(text=f"{amp}   ·   {stream}   ·   {int(data['hz']) / 1000:g} kHz   ·   主机音量 {data['usbvol']} dB{muted}   ·   欠载 {gaps}", fg=TEAL if ok else RED)

    def poll(self):
        while self.session:
            try:
                request, reply = self.session.replies.get_nowait()
            except queue.Empty:
                break
            if request == 'closed':
                self.disconnect(reply, True)
            elif request == 'error':
                self.pending.clear()
                self.notify(reply, True)
            elif request == 'status':
                self.update_status(reply)
                if self.note['text'] == '正在发送…' and not self.pending:
                    self.notify('状态已更新')
            elif request == 'regs':
                self.notify('已读取功放寄存器')
                messagebox.showinfo('功放寄存器  /  HEX', reply.replace(' | ', '\n\n'))
            else:
                key, _, value = request.partition(' ')
                if value and self.pending.get(key) == int(value):
                    self.pending.pop(key)
                self.notify({'save':'设备已保存参数', 'defaults':'已恢复默认，尚未保存',
                             'retry':'正在重启音频链路'}.get(key, '已应用，尚未保存'))
        self.root.after(70, self.poll)


if __name__ == '__main__':
    test = '--self-test' in sys.argv
    win = tk.Tk()
    if test:
        win.withdraw()
    ui = Tuner(win, test)
    if test:
        sample = 'ready=1 error=ESP_OK hz=48000 stream=1 usbvol=-18 drop=0 gap=0 vol=-24 main=0 sub=-3 mute=0 mmute=0 smute=0 gain=-12 sgain=-12 xo=100 hp=1 inv=0'
        ui.update_status(sample)
        win.update_idletasks()
        assert ui.live and ui.values['xo'].get() == 100 and '-18 dB' in ui.state['text']
        ui.close()
    else:
        win.mainloop()
