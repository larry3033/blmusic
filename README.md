# BLMusic · ESP32-WROOM-32E / 双 TAS5828M

ESP-IDF 6.0.2，目标 esp32（非 S3/C3），4 MB Flash，经典蓝牙 A2DP Sink（SBC）+ AVRCP 绝对音量 + SPP。蓝牙名 `ESP32-BLMusic`，串口服务 `BLMusic Control`。未实机验证，首次测试请用限流电源、先断开扬声器，核对输出模式后断电接喇叭。

## 仓库内容

BLMusic 是基于 ESP32 与双 TAS5828M 功放的 2.1 声道音频项目。本仓库只收录源码、配置和测试，不包含构建产物、工具链、固件二进制或备份快照。

| 路径 | 内容 |
|---|---|
| `main/`、`CMakeLists.txt`、`sdkconfig.defaults`、`sdkconfig.community`、`sdkconfig.multi` | 经典 ESP32-WROOM-32E 固件：蓝牙 A2DP Sink、分频 DSP、双功放与提示音 |
| `usb_s3/` | 独立的 ESP32-S3 原生 USB 音频（UAC2 + CDC ACM）固件，接线与使用见 [usb_s3/README.md](usb_s3/README.md) |
| `desktop/` | ESP32-S3 USB 版 Windows 调音台（Python/Tk、pyserial）及打包、协议测试脚本 |
| `blmusic_tuner.pyw`、`start_tuner.bat` | 经典 ESP32 蓝牙 SPP 版 Windows 调音台 |
| `tests/` | 主机端 DSP 响应、反相与满幅测试 |
| `community-bt-611.patch`、`build-community.ps1` | 在 ESP-IDF 6.1.1 / 社区蓝牙组件上启用 AAC、aptX、LDAC 的本地实验补丁与构建脚本；脚本中的工具链路径及第三方组件需自行准备，第三方组件不随仓库分发 |

两个固件均面向双 TAS5828M 功放，但目标芯片、引脚、音频链路和上位机不同，请按对应目录的说明操作。`usb_s3/sdkconfig` 随仓库保存以复现 USB 版构建，首次构建会按 `usb_s3/dependencies.lock` 下载 TinyUSB。Python 上位机依赖：带 Tk 的 Python 3 和 `pyserial`。

## 硬件与首次启动

- I²C：SDA 21 / SCL 22，100 kHz，图中已有 4.7 kΩ 上拉到 3.3 V。PDN 共用 GPIO19，外部下拉必须装好。
- U3：ADR 0 Ω 对地，7 位 0x60，BTL，I2S0 主发送 GPIO27。J3 从 1 到 4 为 L+、L−、R−、R+。
- U5：ADR 1 kΩ 对地，7 位 0x61，PBTL，I2S1 从发送 GPIO32。J4 从 1 到 2 为 SUB−、SUB+。**检查 U5 的 A+/A− 同组并接、B+/B− 同组并接及 ADR，绝不能把两颗的地址电阻装反**。软件无法判断哪颗实际并接。所有喇叭端子浮地，不接地、不共负，不用接地探头夹任一输出。
- BCLK 26、LRCLK 25 由 I2S0 驱动；I2S1 用 GPIO 输入矩阵读同一对引脚，不需要跳线。Philips 标准，16 位双声道，BCLK=32×Fs；44.1/48 kHz 时分别 1.4112/1.536 MHz。16 kHz 输入倍采样至 32 kHz。低音先取 (L+R)/2，再低通，左右槽写同值（PBTL 取左槽）。主路可关闭高通。分频由 ESP32 实现，非 TI PurePath Studio 系数；未加载自定义功放 EQ/DRC。GPIO18 的灯未驱动。
- 核对输入极性、PVDD 储能电容和 3.3 V 稳压输出。图中 24 V/2 A 仅 48 W 输入预算，不能保证三路大音量；固件不是电源限流器。

## WCH-LinkE 手动下载

J2：1 GND 共地，2 TXD0 → WCH RX，3 RXD0 ← WCH TX，4 EN ← RST（确认 3.3 V、可释放高电平），5 BOOT 即 GPIO0，手动短接 GND。串口只用 3.3 V 逻辑，不从下载器给整板供电。WCH-Link 的调试 RST 不一定跟随串口 DTR/RTS；如无法控制 EN，断开 RST 引线后手动短接 EN 到地再松开。

在项目根目录打开 ESP-IDF PowerShell，使用本机环境示例：

```powershell
. C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1
idf.py build
python -m serial.tools.list_ports -v
```

关闭占用串口的程序。当前 WCH-Link SERIAL 是 COM4，插拔后重新确认。按住 BOOT，将 EN 拉低再释放，等待约半秒后释放 BOOT。先读芯片信息，确认 ESP32、Flash 至少 4 MB；如不在下载模式则再做一次手动复位。写入会覆盖原有程序，按需先备份。

```powershell
python -m esptool --chip esp32 -p COM4 -b 115200 --before no-reset --after no-reset flash-id
# 再次手动进入下载模式，然后写入：
python -m esptool --chip esp32 -p COM4 -b 115200 --before no-reset --after no-reset write-flash --flash-mode dio --flash-size 4MB --flash-freq 40m 0x1000 build/bootloader/bootloader.bin 0x8000 build/partition_table/partition-table.bin 0x10000 build/blmusic.bin
idf.py -p COM4 monitor --no-reset
```

保持 BOOT 松开，手动复位。日志 115200 8N1，Ctrl+] 退出。应看到 `both amplifiers initialized` 和 `Discoverable`；若失败不要直接加音量。查 3.3 V、PDN、地址和时钟，尤其 `expected 32fs`、`unexpected DIE_ID` 或 `fault 70..72`。故障后共用 PDN 拉低，排障后才发 `retry`。串口用于下载和日志，不是 SPP 控制口。

## 调音

用系统蓝牙配对播放音乐；安卓经典蓝牙串口工具或 Windows 蓝牙虚拟串口连接同名设备，非 BLE，不是 COM4。iOS 通常不开放通用 SPP，可播放音乐但需另用支持 SPP 的设备调音。SSP 自动确认，旧 PIN 1234；常可发现，仅建议在可信环境使用。

命令小写，每行一条，CR 或 LF 结尾；参数为十进制整数。OK 表示设置已接收，稍后以 `status`、`regs` 检查。示例：

```text
status
regs
vol -30
xo 90
sub -6
save
```

| 命令 | 参数、默认值与效果 |
|---|---|
| `vol` | -80..0 dB，默认 -24；与手机音量衰减相加 |
| `main` / `sub` | 各 -30..0 dB，默认 0 / -3，叠加到主音量；芯片数字音量最低 -100 dB |
| `gain` / `sgain` | 主/低音模拟增益 -15..0 dB，默认各 -12；切换短暂静音，谨慎调大 |
| `mute` / `mmute` / `smute` | 总/主/低音静音 0 或 1，默认 0 |
| `xo` | 40..250 Hz，默认 100，四阶 Linkwitz-Riley 分频 |
| `hp` / `inv` | 主路高通（默认 1）、低音反相（默认 0），取 0 或 1 |
| `save` / `defaults` | 保存到 NVS / 恢复运行时默认值；恢复后需另发 save 才持久化。建议暂停时保存 |
| `help` / `status` | 命令摘要 / 状态；ready=1 表示初始化成功，stream 表示音频活动，phone 为 0..127，drop/gap 为缓冲丢包/欠载计数 |
| `regs` / `retry` | 读取两颗功放关键寄存器（十六进制）/ 重新初始化音频链路 |

核对 `regs`：60 的 02=00，61 的 02=04，两者 33=00、38=20、70/71/72=00；03=0b 为静音播放，03=03 为播放。低音极性以实际扬声器和声学测量为准。不要在线随意改写模式寄存器。

参考：[TI TAS5828M SLASEX7C](https://www.ti.com/lit/ds/symlink/tas5828m.pdf) §7.4.2、§7.5、§8。主机分频测试可用 `cc -O2 tests/dsp_test.c -lm -o dsp_test` 编译运行。测试不覆盖功放实物、蓝牙连接或双 DMA 相位。
