# BLMusic USB 2.1 · ESP32-S3

这个目录是独立的 ESP-IDF 6.0.2 工程。不要在上一级旧蓝牙工程运行烧录命令。使用原生 USB OTG Full Speed，UAC2 扬声器 + CDC ACM 调音串口。面向 Windows 10 1703 以上 / Windows 11。固定 48 kHz、16 位、双声道 PCM；电脑混音器负责源采样率转换。非蓝牙版，不需要 WCH-Link。调音台关闭后照常播放。

## 接线和首次通电

|信号|ESP32-S3 GPIO|
|---|---:|
|SUBDATA，I2S1 从机 TX → U5 SDIN|4|
|LRCLK，I2S0 输出、I2S1 输入，两颗功放共用|5|
|BCLK，I2S0 输出、I2S1 输入，两颗功放共用|6|
|DSDATA，I2S0 主机 TX → U3 SDIN|7|
|AMP_PDN，外部 10 kΩ 下拉|40|
|SDA，4.7 kΩ 上拉至 3.3 V|41|
|SCL，4.7 kΩ 上拉至 3.3 V|42|
|原生 USB D− / D+|19 / 20|

用数据线接开发板原生 USB 口（不是 USB-UART 口）。功放独立供电，与 S3 共地；不要把 24 V 接到开发板或 USB，不要让外部稳压器与开发板电源互相反灌。若板子自供电，USB 插拔检测与 VBUS 隔离须按硬件设计处理，本版未使用额外 VBUS 检测 GPIO。GPIO40~42 不可同时接外部 JTAG。

先断电核对 U3 ADR=0 Ω 对地（0x60，BTL），U5 ADR=1 kΩ 对地（0x61，PBTL），确认 U5 同一组 A± 并接、B± 并接，地址不可调换。喇叭输出均浮地，不接地、不共负极。首次建议不接喇叭、限流上电，检查 `regs` 后再断电接喇叭。若只接 S3 没接功放，仍可连接调音台，但应报告功放故障。排障后点“重启音频”。

## 构建与烧录

确认 Flash 至少 4 MB，当前配置 DIO 80 MHz；若模块需要其他 Flash 参数先改配置。烧录前备份原程序。按住 BOOT、按一下 RESET 后释放 BOOT，查看新端口。默认命令示例中的 COM5 需按实际更改。

```powershell
. C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1
python -m serial.tools.list_ports -v
python -m esptool --chip esp32s3 -p COM5 flash-id
# 在含本说明的 usb_s3 目录运行，首次构建需联网下载 TinyUSB
idf.py build
idf.py -p COM5 flash
```

如只用发布包，**不用再执行上面的 flash**，可直接把合并镜像写到 0x0。合并镜像会覆盖固件、分区表和中间的 NVS 设置；保留同分区布局设置请使用上面的 idf.py flash。

```powershell
python -m esptool --chip esp32s3 -p COM5 write-flash 0x0 BLMusic-S3-full.bin
```

松开 BOOT，按 RESET。运行时 USB 从下载调试口 303A:1001 切换到音频复合设备 303A:4011，串口号可能改变。再次下载时手动进入 BOOT 模式。调试日志从 UART0 输出，不占用调音串口。VID/PID 为开发测试配置，量产需使用获授权的标识并同步修改上位机。

## 使用

1. Windows 设置 → 系统 → 声音 → 输出，选 BLMusic USB 2.1。先把 Windows 音量调低。若看不到设备，检查 USB 数据线和原生接口。
2. 运行 BLMusicTuner.exe，刷新并连接自动选中的 USB CDC 串口。检查功放就绪、采样率和寄存器：60 的 02=00，61 的 02=04，两者 33=00、38=20、70~72=00；播放时 03=03，静音时 03=0b。BCLK 1.536 MHz、LRCLK 48 kHz。若异常，停止播放并排查电源、地址、时钟和连线。
3. 调节总音量、主路与低音衰减/模拟增益、静音、分频和反相。默认总音量 −24 dB、低音 −3 dB、模拟增益各 −12 dB。Windows 音量与本地衰减叠加，Windows 静音独立。建议暂停音乐后保存；“恢复默认”后需保存才会跨重启生效。
4. 设备接收两声道；低音由 ESP32-S3 取 (L+R)/2 后四阶 Linkwitz-Riley 低通，送 I2S1 左右两槽，PBTL 取左槽。主路默认匹配高通，分频 100 Hz，可设 40~250 Hz。功放通过 I²C 调音量、静音和增益；未载入自定义 PurePath EQ/DRC。不同步时 USB FIFO 反馈调整主机发包，gap 为欠载计数。

CDC 使用 DTR=1，115200 8N1，ASCII 单行 CR/LF。`help` 查命令，`status` 查状态，`regs` 查寄存器，`retry` 重启音频，`save` 保存，`defaults` 恢复。参数指令示例：`vol -30`、`main -2`、`sub -6`、`gain -12`、`sgain -12`、`xo 90`、`hp 1`、`inv 0`、`mute 0`、`mmute 0`、`smute 0`。不要同时用其他串口工具和调音台打开端口。

## 验证范围

已完成编译、USB 描述符静态核验、主机 DSP 测试和上位机模拟协议测试。Windows 实际枚举、长时间播放、I²S 两路相位、功放响应与实际音质仍需上板确认。调音台源码在 desktop 目录，使用带 Tk 的 Python 3 和 pyserial，打包脚本为 build.ps1。
