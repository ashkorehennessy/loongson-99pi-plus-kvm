# Loongson 99Pi Plus KVM

面向龙芯 2K0300 久久派 Plus 的轻量级 IP-KVM。视频由 MS2109 UVC
采集卡输出 MJPEG，键盘和鼠标通过 UART 驱动 CH9329，也保留了 ESP32-S3
USB HID 固件作为备选后端。

项目针对定制内核 + ImmortalWrt 用户空间环境开发，不替换久久派 Plus
原有的 U-Boot、内核或设备树。

## 预览

![99Pi Plus KVM Web 界面](docs/preview.png)

## 功能

- 浏览器内显示 uStreamer MJPEG 画面
- MS2109 HDMI 音频采集，浏览器按需播放且无人收听时保持空闲
- CH9329 键盘、绝对鼠标、按键和滚轮
- BIOS、GRUB、rEFInd 等操作系统启动前环境可用
- Ctrl+Alt+Del、Alt+F4、Win、F1–F12 等远程快捷键
- 自动释放键鼠状态和 UART 盲发模式
- 按真实视频区域换算绝对鼠标坐标，忽略 letterbox 黑边
- 静态画面相同帧丢弃
- 三个一键视频预设：720p20、720p15、1080p8
- LuCI 配置、状态显示和服务重启
- 视频与键鼠服务分离，切换预设不会中断控制通道
- 采集卡冷启动未就绪或重新插入后，视频服务会持续重试并自动恢复

## 目录

```text
.
├── kvm/                       ImmortalWrt/OpenWrt 核心包
│   ├── src/                   WebSocket、UART、CH9329 后端
│   └── files/                 procd 服务、UCI 配置和 Web UI
├── luci-app-loongson-kvm/     LuCI JavaScript 应用
├── firmware/esp32-s3/         ESP32-S3 USB HID 备选固件
├── tools/ch9329-config.py      CH9329 波特率配置工具
└── LICENSES/                  许可证文本
```

## 硬件连接

当前推荐使用 CH9329：

```text
99Pi UART TX  ─── CH9329 RX
99Pi GND      ─── CH9329 GND
CH9329 USB    ─── 被控电脑
MS2109 USB    ─── 99Pi USB Host
MS2109 HDMI   ─── 被控电脑 HDMI 输出
```

UART 使用 `115200 8N1`。久久派 ttyS0 的 RX 路径不可靠，因此默认启用盲发，
不依赖 CH9329 ACK。CH9329 初次配置可使用：

```sh
python3 tools/ch9329-config.py /dev/ttyUSB0 --current-baud 9600 --baud 115200
```

## 加入 ImmortalWrt 源码树

作为自定义 feed 使用：

```sh
echo 'src-git loongson_kvm https://github.com/ashkorehennessy/loongson-99pi-plus-kvm.git' >> feeds.conf.default
./scripts/feeds update loongson_kvm
./scripts/feeds install -a -p loongson_kvm
make menuconfig
```

选择：

```text
Utilities  ---> loongson-kvm
LuCI       ---> Applications ---> luci-app-loongson-kvm
```

然后按正常 ImmortalWrt 流程编译，或只编译相关包。

## 安装

从 GitHub Releases 下载与目标架构匹配的 APK，然后执行：

```sh
apk add --allow-untrusted \
  /tmp/loongson-kvm-0.2.0-r1.apk \
  /tmp/luci-app-loongson-kvm-0.2.0-r1.apk

/etc/init.d/kvm enable
/etc/init.d/kvm-video enable
/etc/init.d/kvm restart
/etc/init.d/kvm-video restart
```

默认端口：

- `8080/tcp`：Web UI 和 MJPEG
- `8081/tcp`：键鼠 WebSocket
- `8082/tcp`：PCM 音频 WebSocket

LuCI 入口位于“服务 → KVM”。

## HDMI 音频

MS2109 同时提供 UVC 视频和 USB Audio Class 音频接口。专用内核需要启用：

```text
CONFIG_SND=y
CONFIG_SND_PCM=y
CONFIG_SND_USB_AUDIO=y
```

默认通过原生 ALSA 设备 `hw:CARD=U0x345f0x2109,DEV=0` 读取 48 kHz、
16-bit HDMI PCM，并在网页端按“开启声音”
后才开始采集。单声道约占 768 kbit/s，双声道约占 1.536 Mbit/s；可在 LuCI
的“音频”页切换。使用 ALSA card ID 而不是 `card0`，因此声卡编号变化不会选错设备。
为兼容“定制 6.9 内核 + ImmortalWrt 用户空间”，核心 APK 私有携带 `libasound`
及直接访问硬件 PCM 所需的最小 ALSA 配置，
不会依赖或安装 ImmortalWrt 构建出的其他内核版本的 `kmod-sound-core`。

## ttyS0 控制台共存

可以保留 `console=ttyS0,115200` 以观察 U-Boot 和内核早期启动，但建议停止
ttyS0 登录终端，并在 `/etc/rc.local` 的 `exit 0` 之前加入：

```sh
dmesg -n 1
```

这样可减少运行期 printk 与 CH9329 数据包争用。删除 ttyS0 登录终端前请确认
网络管理通道可靠。

## 安全边界

当前项目面向可信局域网或私有组网，没有应用层登录认证。不要把 8080、8081 和 8082
直接映射到公网；接入 EasyTier、WireGuard 等网络时，应使用强密钥和防火墙限制
可访问节点。

## 已知限制

- MS2109 不支持通过 `VIDIOC_S_JPEGCOMP` 调节硬件 JPEG 质量。
- MJPEG 带宽明显高于 H.264；本项目优先选择低延迟和低 CPU 占用。
- 相同帧丢弃降低的是静态场景平均带宽，不降低持续变化画面的峰值带宽。
- ttyS0 仍是内核控制台时，紧急 printk 理论上仍可能与 UART 数据交错。

## 作者

OpenAI Codex `<codex@openai.com>`

## 许可证

- `kvm/`、`firmware/` 和 `tools/`：GPL-2.0-only
- APK 私有携带的 alsa-lib：LGPL-2.1-or-later
- `luci-app-loongson-kvm/`：Apache-2.0

完整文本见 `LICENSES/`。
