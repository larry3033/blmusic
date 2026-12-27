"""BLMusic 蓝牙调音台：Python 3 + tkinter + pyserial。"""
import queue
from pathlib import Path
import sys
import threading
import tkinter as tk
from tkinter import ttk, messagebox
sys.path.insert(0, str(Path(__file__).resolve().parent / '.tuner_lib'))
import serial
from serial.tools import list_ports


def exchange(port, cmd):
    port.write((cmd + '\n').encode('ascii'))
    line = port.readline(512)
    if not line.endswith(b'\n'):
        raise IOError('设备未完整回复，请检查蓝牙连接')
    reply = line.decode('ascii').strip()
    if cmd == 'status':
        data = dict(item.split('=', 1) for item in reply.split())
        if 'ready' not in data or 'error' not in data:
            raise IOError('未识别设备')
        return data
    if cmd=='retry' and reply=='OK restarting':
        return
    expected = 'OK saved' if cmd == 'save' else 'OK ' + cmd.replace(' ', '=')
    if reply != expected:
        raise IOError(reply or '指令未确认')


def worker(requests, results):
    port = None
    while True:
        cmd = requests.get()
        try:
            if cmd in ('close', 'quit'):
                if port:
                    port.close()
                port = None
                if cmd == 'quit':
                    return
                results.put(('closed', None))
                continue
            if cmd.startswith('open '):
                port = serial.Serial(cmd.split()[1], 115200, timeout=3, write_timeout=2)
                port.reset_input_buffer()
                cmd = 'status'
            if port is not None:
                results.put((cmd, exchange(port, 'status' if cmd=='monitor' else cmd)))
        except Exception as exc:
            if port:
                port.close()
            port = None
            results.put(('error', str(exc)))


class Tuner:
    def __init__(self, root):
        self.root = root
        self.requests, self.results = queue.Queue(), queue.Queue()
        self.values, self.pending, self.controls = {}, {}, []
        self.online = False
        self.monitor_pending=False
        self.dirty=False
        self.auto=tk.BooleanVar(value=True)
        root.title('BLMusic  •  2.1 蓝牙调音台')
        root.option_add('*Font', '{Microsoft YaHei UI} 10')
        root.columnconfigure(0, weight=1)
        panel = ttk.Frame(root, padding=16)
        panel.grid(sticky='ew')
        panel.columnconfigure(0, weight=1)
        bar = ttk.Frame(panel)
        bar.grid(sticky='ew')
        ttk.Label(bar, text='BLMusic  2.1', font=('Microsoft YaHei UI', 16, 'bold')).pack(side='left')
        self.link = ttk.Button(bar, text='连接', command=self.connect)
        self.link.pack(side='right')
        self.port = ttk.Combobox(bar, width=9, state='readonly', postcommand=self.ports)
        self.port.pack(side='right', padx=8)
        self.ports()
        self.port.set('COM9')
        self.info = ttk.Label(panel, text='未连接 · 请选择蓝牙串口', foreground='#146383', wraplength=450)
        self.info.grid(sticky='w', pady=8)
        self.tas_status = ttk.Label(panel,text='',foreground='#146383')
        self.tas_status.grid(sticky='w',pady=(0,6))
        shell=panel
        tabs=ttk.Notebook(shell)
        tabs.grid(sticky='ew')
        tune=ttk.Frame(tabs,padding=8)
        tune.columnconfigure(0,weight=1)
        panel=ttk.Frame(tabs,padding=12)
        panel.columnconfigure(0,weight=1)
        tabs.add(tune,text='  日常调音  ')
        tabs.add(panel,text='  设备状态与高级设置  ')
        ttk.Checkbutton(panel,text='每 3 秒更新状态（不改动调音参数）',variable=self.auto).grid(sticky='w',pady=(0,8))
        self.load = ttk.Label(panel, text='连接后显示 CPU 占用和空闲堆内存')
        self.load.grid(sticky='w')
        self.diag = ttk.Label(panel, text='')
        self.diag.grid(sticky='w')
        self.buffer=ttk.Label(panel,text='')
        self.buffer.grid(sticky='w',pady=4)
        self.stats=ttk.Label(panel,text='')
        self.stats.grid(sticky='w')
        ttk.Separator(panel).grid(sticky='ew',pady=12)
        options = ttk.Frame(panel)
        options.grid(sticky='ew', pady=4)
        ttk.Label(options,text='编码测试').pack(side='left')
        self.policy = ttk.Combobox(options,width=10,values=('auto','SBC','AAC','aptX','aptX-HD','aptX-LL','LDAC'))
        self.policy.pack(side='left',padx=5)
        self.apply_policy = ttk.Button(options,text='写入 · 重启生效',command=lambda:self.action('codec '+self.policy.get()))
        self.apply_policy.pack(side='left')
        self.retry = ttk.Button(options,text='重试功放',command=self.retry_amp)
        self.retry.pack(side='right')
        self.has_policy=False
        self.failed=False
        advanced=ttk.LabelFrame(panel,text='分频诊断 · 日常使用无需操作',padding=8)
        advanced.grid(sticky='ew',pady=10)
        voice=ttk.LabelFrame(panel,text='开机 / 连接 / 断开提示音 · 当前固件固定值（只读）',padding=10)
        voice.grid(sticky='ew',pady=4)
        ttk.Label(voice,text='数字音量 −12 dB   ·   主声道增益 −6 dB   ·   中低音增益 0 dB\n录音混音衰减约 −12 dB。播放时音乐淡出，结束后恢复。\n不跟随音乐音量；音源为零或已静音时仍受静音控制。\n以上为本版固件设定，不是设备实时回读。',justify='left').pack(anchor='w')
        panel=tune
        for title, sliders, switches in [
            ('音乐输出', [('vol', '总音量', -80, 0)], [('mute', '全部静音（含提示音）')]),
            ('主声道', [('main', '音量', -30, 0), ('gain', '模拟增益', -15, 0)],
             [('mmute', '主声道静音'), ('hp', '启用高通')]),
            ('中低音', [('sub', '音量', -30, 0), ('sgain', '模拟增益', -15, 0), ('xo', '分频点', 0, 1000)],
             [('smute', '中低音静音'), ('inv', '相位反转')])]:
            box = ttk.LabelFrame(panel, text=title, padding=10)
            box.grid(sticky='ew', pady=4)
            box.columnconfigure(1, weight=1)
            for i, (key, name, lo, hi) in enumerate(sliders):
                ttk.Label(box, text=name, width=9).grid(row=i, column=0, sticky='w')
                var = self.values[key] = tk.IntVar(value=lo)
                unit = ' Hz' if key == 'xo' else ' dB'
                label = ttk.Label(box, width=9, anchor='e', text='—')
                label.grid(row=i, column=2)
                scale = tk.Scale(box, from_=lo, to=hi, variable=var, showvalue=False,
                                 orient='horizontal', length=290, highlightthickness=0,
                                 troughcolor='#c3dce6', sliderlength=18, bd=1)
                scale.grid(row=i, column=1, sticky='ew', pady=4)
                if key == 'xo':
                    self.xo = scale
                    self.range_note = ttk.Label(box, text='0–1000 Hz · 0 Hz 中低音静音，主声道全频')
                    self.range_note.grid(columnspan=3, sticky='w')
                self.controls.append(scale)
                var.trace_add('write', lambda *_, k=key, l=label, u=unit: self.changed(k, l, u))
            row = ttk.Frame(box)
            row.grid(columnspan=3, sticky='w', pady=(6, 0))
            for key, name in switches:
                var = self.values[key] = tk.IntVar()
                button = ttk.Checkbutton(row, text=name, variable=var, command=lambda k=key: self.send(k))
                button.pack(side='left', padx=(0, 24))
                self.controls.append(button)
        modes=ttk.Frame(panel)
        modes.grid(sticky='ew',pady=4)
        self.eq_names=('ESP32 软件分频','手册版 ÷2','功放 DSP 1×（推荐）','低频预检')
        self.eq_buttons=[]
        self.active_eq='off'
        self.verified=False
        self.extended_eq=False
        self.testing=False
        for i in (2,0,1,3,4):
            button=ttk.Button(modes if i in (0,2) else advanced,text=self.eq_names[i] if i<4 else '确认正常',command=lambda i=i:self.switch_eq(i))
            button.pack(side='left',expand=True,fill='x')
            self.eq_buttons.append((i,button))
        panel=shell
        self.has_tas=False
        actions = ttk.Frame(panel)
        actions.grid(sticky='ew', pady=(10, 0))
        for title, cmd in [('读取设备', 'status'), ('保存到设备', 'save')]:
            button = ttk.Button(actions, text=title, command=lambda c=cmd: self.action(c))
            button.pack(side='left', expand=True, fill='x', padx=3)
            self.controls.append(button)
        self.save_button=button
        self.notice=ttk.Label(panel,text='调节即时生效，保存后断电保留。调增益前请先降低音量。')
        self.notice.grid(pady=(10, 0))
        self.enable(False)
        threading.Thread(target=worker, args=(self.requests, self.results), daemon=True).start()
        root.protocol('WM_DELETE_WINDOW', self.close)
        root.after(60, self.poll)
        root.after(3000,self.monitor)

    def monitor(self):
        if self.auto.get() and self.online and not self.monitor_pending and not self.pending and self.requests.empty():
            self.monitor_pending=True
            self.requests.put('monitor')
        self.root.after(3000,self.monitor)

    def ports(self):
        self.port['values'] = [p.device for p in list_ports.comports() if 'BTHENUM' in p.hwid.upper() or '蓝牙' in p.description or 'Bluetooth' in p.description] or ['COM9']

    def enable(self, on):
        self.online = on
        for i,button in self.eq_buttons:
            allowed=on and self.has_tas and (i<2 or self.extended_eq)
            if i==2: allowed=allowed and (self.verified or self.active_eq=='probe')
            if i==4: allowed=allowed and self.active_eq=='TAS-full' and not self.verified
            button.configure(state='normal' if allowed else 'disabled')
        self.policy.configure(state='readonly' if on and self.has_policy else 'disabled')
        self.apply_policy.configure(state='normal' if on and self.has_policy else 'disabled')
        self.retry.configure(state='normal' if on and self.failed else 'disabled')
        for control in self.controls:
            control.configure(state='normal' if on else 'disabled')
        if self.testing: self.save_button.configure(state='disabled')

    def switch_eq(self,i):
        if i==3:
            if self.values['xo'].get()<20:
                messagebox.showinfo('低频预检','请先将分频点设为 100 Hz 以上。')
                return
            if not messagebox.askokcancel('低频预检','先用软件分频，建议分频 500 Hz、总音量 −36 dB。预检给两片功放加无反馈滤波。用假负载对比中低音 100 Hz 和主声道 1 kHz，若只下降约 6 dB，不要试论坛版。'): return
        if i==2 and not self.verified:
            if not messagebox.askyesno('论坛版试音','仅在预检时两声道均已确认适用直接系数后继续。错误反馈可能导致自激。请使用假负载、降低音量，确认继续？'): return
        if i==4:
            if self.values['vol'].get()>-36:
                messagebox.showinfo('确认正常','先把总音量设到 −36 dB 或更低。'); return
            if not messagebox.askyesno('解除试音限制','确认两路均正常且无自激？确认后可逐步提高音量，点击保存才会断电保留。'): return
        self.action('verified 1' if i==4 else 'tas '+str(i))

    def retry_amp(self):
        if messagebox.askyesno('重新初始化','请暂停播放并检查功放接线、供电及温度。确认安全后重试？'):
            self.action('retry')

    def connect(self):
        self.link.configure(state='disabled')
        self.port.configure(state='disabled')
        if self.online:
            self.cancel()
            self.enable(False)
            self.requests.put('close')
        else:
            self.info.configure(text='正在连接并读取设备…')
            self.requests.put('open ' + self.port.get())

    def changed(self, key, label, unit):
        label.configure(text=str(self.values[key].get()) + unit)
        if self.online:
            if key in self.pending:
                self.root.after_cancel(self.pending[key])
            self.pending[key] = self.root.after(160, self.send, key)

    def send(self, key):
        self.pending.pop(key, None)
        if self.online:
            self.requests.put(f'{key} {self.values[key].get()}')

    def cancel(self):
        for timer in self.pending.values():
            self.root.after_cancel(timer)
        self.pending.clear()

    def action(self, cmd):
        keys = list(self.pending)
        self.cancel()
        for key in keys:
            self.send(key)
        self.enable(False)
        self.link.configure(state='disabled')
        self.requests.put(cmd)

    def poll(self):
        while not self.results.empty():
            cmd, data = self.results.get_nowait()
            if cmd in ('error', 'closed'):
                self.cancel()
                self.enable(False)
                self.port.configure(state='readonly')
                self.link.configure(text='连接', state='normal')
                self.info.configure(text=data or '已断开')
                self.load.configure(text='未连接')
                self.diag.configure(text='')
                self.tas_status.configure(text='')
                self.stats.configure(text='')
                self.buffer.configure(text='')
                self.monitor_pending=False
                self.dirty=False
                self.notice.configure(text='未连接')
            elif cmd in ('status','monitor'):
                refresh=cmd=='monitor'
                if refresh:
                    self.monitor_pending=False
                    if not self.online: continue
                try:
                    values = {k: int(data[k]) for k in self.values}
                    self.has_policy='policy' in data
                    self.has_tas='tas' in data
                    self.extended_eq='verified' in data
                    self.verified=data.get('verified')=='1'
                    self.active_eq=data.get('lr4','off')
                    self.testing=data.get('tas')=='3' or (data.get('tas')=='2' and not self.verified)
                    text={'TAS':'功放 DSP','ESP':'ESP32 软件','off':'未就绪','TAS-half':'手册版 ÷2','TAS-full':'功放 DSP 1×','probe':'低频预检'}.get(self.active_eq,'旧固件')
                    fallback='（已回退）' if self.active_eq=='ESP' and data.get('tas','0')!='0' else ''
                    self.tas_status.configure(text='实际分频：'+text+fallback+' · '+data.get('applied_xo',data['xo'])+' Hz'+(' · 试音限制 −36 dB，不能保存' if self.testing else ''))
                    if not refresh: self.policy.set(data.get('policy',''))
                    self.failed=data['ready']!='1' or data['error']!='ESP_OK'
                    self.diag.configure(text=f"音源音量 {data.get('phone','—')}/127   DMA 异常 {data.get('dma','—')}   欠载 {data.get('gap','—')}   丢弃 {data.get('drop','—')}   输出 {data.get('bits','16')} bit")
                    size=int(data.get('pcm_bytes',0))
                    self.buffer.configure(text=f"PCM 缓冲 {size//1024} KiB   ·   当前 {data.get('fifo','—')} / {size//6} 帧   ·   目标 {data.get('target','—')} 帧" if size else 'PCM 缓冲未知')
                    self.stats.configure(text=f"等待 {data.get('wait','—')}   ·   媒体错误 {data.get('mediaErr','—')}   ·   aptX 同步异常 {data.get('phase','—')}   ·   恢复 {data.get('recoveries','—')}")
                    if not refresh:
                        extended = data.get('xo_max') == '1000'
                        self.xo.configure(from_=0 if extended else 40, to=1000 if extended else 250)
                        self.range_note.configure(text='0 Hz 关闭中低音 · 低于 20 Hz 自动使用软件分频' if extended else '旧固件仅支持 40–250 Hz，请更新固件')
                        for k, v in values.items():
                            self.values[k].set(v)
                        self.notice.configure(text='尚未保存，断电可能丢失' if self.dirty else '已读取设备参数 · 调节增益前请先降低音量')
                    self.info.configure(text=f"已连接  ·  {data.get('codec','未知编码')}  ·  {int(data['hz'])/1000:g} kHz  ·  " + ('播放中' if data['stream']=='1' else '待机'))
                    if self.failed:
                        self.info.configure(text=f"功放停机 · {data['error']} · {data.get('reason','未知')} · {data.get('codec','未知编码')}")
                    if 'cpu0_x10' in data:
                        a,b = int(data['cpu0_x10'])/10, int(data['cpu1_x10'])/10
                        self.load.configure(text=f"CPU0 {a:.1f}%  ·  CPU1 {b:.1f}%  ·  平均 {(a+b)/2:.1f}%  ·  空闲堆 {int(data['heap'])/1024:.1f} KiB")
                    else:
                        self.load.configure(text='暂无 CPU 数据 · 请稍后读取或更新固件')
                except (KeyError, ValueError):
                    self.requests.put('close')
                    continue
                if refresh:
                    self.retry.configure(state='normal' if self.failed else 'disabled')
                    continue
                self.enable(True)
                self.link.configure(text='断开', state='normal')
            elif cmd.startswith(('tas ','verified ')):
                self.dirty=True
                self.info.configure(text='切换分频中，保存到设备后断电保留')
                self.root.after(650,lambda:self.requests.put('status'))
            elif cmd=='retry':
                self.info.configure(text='正在重新初始化功放…')
                self.root.after(650,lambda:self.requests.put('status'))
            elif cmd.startswith('codec '):
                self.enable(True)
                self.link.configure(state='normal')
                self.notice.configure(text='已写入 '+cmd.split()[1]+' · 按 RST 后重连音源，保留 SBC 兜底')
            elif cmd == 'save':
                self.enable(True)
                self.link.configure(state='normal')
                self.dirty=False
                self.notice.configure(text='已保存到设备，断电保留')
            else:
                self.dirty=True
                self.notice.configure(text='已调节 · 尚未保存到设备')
        self.root.after(60, self.poll)

    def close(self):
        self.cancel()
        self.requests.put('quit')
        self.root.destroy()


if __name__ == '__main__':
    root = tk.Tk()
    Tuner(root)
    root.mainloop()
