# Near-DAP · E528H-WS63 无线星闪（SLE）与 Wi-Fi CMSIS-DAP 调试探针

[English](README.md) | **简体中文**

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
[![CMSIS-DAP](https://img.shields.io/badge/CMSIS--DAP-v2.1.2-brightgreen.svg)](source/e528h_dap/cmsis_dap/LICENSE)
[![Python](https://img.shields.io/badge/Python-3.8%2B%20零第三方依赖-informational.svg)](pyproject.toml)

**Near-DAP** 让一块或两块烧录**同一份统一固件**的 **E528H-WS63** 开发板组成高性能无线**星闪（SLE）**、**Wi-Fi** 或**有线** **CMSIS-DAP v2/v1** 调试探针，并通过零第三方依赖的纯 Python **USB/IP v1.1.1** 服务端配合 Windows 微软签名驱动 [`usbip-win2`](https://github.com/vadimgrn/usbip-win2)，在电脑端原生枚举为标准 **USB CMSIS-DAP** 探针，同时兼容 **OpenOCD TCP** 桥接。

```mermaid
flowchart LR
    IDE["Keil / OpenOCD / pyOCD / probe-rs / EmberProbe"]
    subgraph Host["电脑端 (host/near_dap)"]
        USBIP["虚拟 USB CMSIS-DAP v2/v1\n(USB/IP 127.0.0.1:3240 + usbip-win2)"]
        TCP["OpenOCD TCP 桥\n(127.0.0.1:4441)"]
    end
    HBoard["主机端 E528H-WS63\n(CH330N 串口 921600/2M 二进制)"]
    TBoard["目标端 E528H-WS63\n(统一固件)"]
    MCU["目标 MCU\n(SWD: SWCLK / SWDIO / GND)"]

    IDE -->|WinUSB Bulk 512B / HID 64B| USBIP
    IDE -->|CMSIS-DAP TCP| TCP
    USBIP -->|USB 串口| HBoard
    TCP -->|USB 串口| HBoard
    HBoard <-->|"星闪 4M PHY / 1.50 ms / 1500B MTU\n(SSAP 加密链路)"| TBoard
    USBIP -.->|"Wi-Fi 2.4 GHz TCP :4441\n(单板无线模式)"| TBoard
    TBoard <-->|SWD 3.3V| MCU
```

---

## 核心特性

- **单一固件，自动识别角色**：两块 E528H-WS63 烧录同一份 `e528h-near-dap.fwpkg`。上电默认作为 `TARGET` 广播等待连接；电脑端工具连接后自动将电脑侧板卡切换为 `HOST` 扫描配对。也支持通过 AT 命令将角色或指定对端 MAC 持久化写入 WS63 NV（`0x5280`）。
- **极致无线吞吐与采样性能**：
  - 电脑端采用 Win32 `FILE_FLAG_OVERLAPPED` 全双工异步串口 I/O，自动经 `AT+E5BIN=921600`（推流基准默认 `2000000`）升级为无回显二进制帧协议（`CRC-16/CCITT`、25 ms 截断重同步、8 槽 `(type, seq)` 幂等缓存、Go-Back-N 严格保序，退出自动恢复 115200 AT，并兼容旧版 115200 AT 64B 模式）。
  - 星闪侧自动协商 `MTU 1500`、`DLE 1500`、`4M PHY / MCS 10`、`1.50 ms`（`0x0C`）零休眠间隔及硬件 TX Credit 流控。
  - CMSIS-DAP 扩展至 **`512 B × 6` 流水线**，在 STM32H750 上无线实测变量轮询最高 **`627 Hz`**（USB/IP v2 **`618 Hz`**），508 B 连续块读 **`81.99 KiB/s`**，504 B 连续块写 **`78.41 KiB/s`**。
  - **板端自主定时采样 + 批量单向推流（SLE 无线 / Wi-Fi / 有线统一后端）**：PC 仅需下发一次变量地址列表（最多 **32** 个变量）与采样率，目标端 WS63 通过独立硬件定时器 `TIMER_2`（自动读取 24/40 MHz TCXO 时钟）在 SRAM 中直接高速本地 SWD 采样（单变量仅 **13–17 µs**，零往返开销），攒满带微秒时间戳的 `1200–1360 B` 批量大帧后经 **SLE 4M + 2M UART**、**Wi-Fi TCP (`:4441`)** 或 **有线直连 2M UART（`BIN_CMD_STREAM_CTRL_WIRED` / 本地双模 TCP 桥 `127.0.0.1:4441`）** 单向连续推流；同时保持标准 OpenOCD（USB/IP v2/v1、TCP `:4441` 与传统 115200 AT）完全兼容（可使用 `python .\tools\benchmark_stream.py --port COMx [--wired]` 或 `--tcp-host 127.0.0.1 --tcp-port 4441` 复现基准）。
- **无硬件 USB 外设也能枚举为标准 USB CMSIS-DAP**：WS63 芯片本身不含 USB 控制器，E528H 的 Type-C 仅连接 CH330N 串口芯片。`near-dap` 通过纯 Python 标准库实现本地 USB/IP 服务端，暴露 **CMSIS-DAP v2 High-Speed 512 B WinUSB**（含 Microsoft OS 2.0/1.0 描述符，Windows 免驱加载 WinUSB）或 **CMSIS-DAP v1 64 B HID**，让 Keil MDK、标准 OpenOCD、pyOCD、probe-rs、EmberProbe 等直接枚举。
- **单板 Wi-Fi DAP 模式**：单块目标端 E528H-WS63 可通过 2.4 GHz WPA2-PSK 接入可信局域网（凭据仅存 RAM、单 IPv4 白名单、板端 HMAC/DMAC 低延迟发包优化），既可由 OpenOCD TCP 直连，也可经 `start_virtual_dap.ps1 -WifiHost` 映射为本机虚拟 USB CMSIS-DAP v2 设备。

---

## 平台与运行环境支持矩阵

| 模块 | Windows 10/11 | Linux / macOS | 说明 |
| --- | :---: | :---: | --- |
| 虚拟 USB/IP（串口星闪 / 有线模式） | ✅ | ❌ | 依赖 Win32 `Kernel32`/`WinMM` 重叠串口与 `usbip-win2` |
| Wi-Fi DAP（`--wifi-host` / OpenOCD TCP / `benchmark`） | ✅ | ✅ | 纯 Python 3.8+ 标准库（Linux 可配合 `usbip` vhci） |
| 固件从源码构建（`build.ps1` + `fbb_ws63`） | ✅ | ⚠️ | `build.ps1` 面向 Windows HiSpark 工具链；Linux 可直接用 SDK CMake |
| 自动化协议单测（`tests/test_dap_usbip.py`） | ✅ | ✅ | 零第三方依赖，离线 < 1 秒跑完 |

---

## 仓库结构

| 路径 | 内容 |
| --- | --- |
| [`source/e528h_dap/`](source/e528h_dap/) | 统一固件源码（AT/高速二进制串口、星闪传输、Wi-Fi TCP DAP、SWD GPIO、Arm CMSIS-DAP v2.1.2） |
| [`CMakeLists.txt`](CMakeLists.txt)、[`main/CMakeLists.txt`](main/CMakeLists.txt)、[`fbb-project.toml`](fbb-project.toml)、[`build.ps1`](build.ps1) | WS63 外置工程定义与 Windows 构建脚本 |
| [`host/near_dap/`](host/near_dap/) | 模块化纯标准库 Python 主机包（USB/IP 服务端、OpenOCD TCP 桥、串口/Wi-Fi 后端、基准工具） |
| [`tools/`](tools/) | 兼容 CLI 入口（`dap_usbip.py`、`benchmark_dap.py`）、PowerShell 启动/配网脚本、OpenOCD `.cfg` 配置、OpenWrt Lua 基准脚本 |
| [`tests/`](tests/) | USB/IP、MS OS 描述符、二进制帧、Wi-Fi 流水线与安全/并发边界自动化单测 |
| [`docs/`](docs/) | [线缆/AT/二进制协议规范](docs/protocol.md) 与 [Wi-Fi 延迟审计与优化分析](docs/wifi-latency-analysis.md) |
| [`pyproject.toml`](pyproject.toml) | Python 包配置（提供 `near-dap` 与 `near-dap-bench` 命令） |

---

## 硬件接线（目标端 E528H-WS63 ↔ 目标 MCU）

| 目标端 E528H-WS63 | 目标 MCU（SWD，3.3 V 电平） |
| --- | --- |
| `IO12`（`GPIO12`） | `SWCLK` |
| `RX1`（`GPIO16`） | `SWDIO` |
| `GND` | `GND` |

USB-C 接口朝下时，图中标注的是右侧从上往下第 5 至第 7 个孔，`GND` 紧邻 `IO12` 上方。

![E528H-WS63 正面俯视图，右侧标出了 GND、SWCLK（IO12）和 SWDIO（RX1）](docs/images/e528h-ws63-swd-pinout.png)

`RX1` 下方的 `TX1` 请留空。Near-DAP 应用固件将 `TX1` 设为高阻输入，并关闭经排针输出的 UART1 日志。板卡断电时，外部电压仍可能经 `TX1` 倒灌。

> 目标端 E528H 与目标 MCU 分别独立供电，SWD 为 3.3 V 电平。此三线接法不含 `NRST`（OpenOCD 配置为 `reset_config none`）。每块板根据 WS63 eFuse Die-ID 自动生成唯一 SLE 地址。

---

## 获取与烧录统一固件

预编译固件包（`e528h-near-dap.fwpkg` 与 `SHA256SUMS.txt`）统一通过仓库 **Releases** 页面发布（不直接入 Git 历史）；你也可以按[从源码构建](#从源码构建)自行编译（输出位于 `build\unified\e528h-near-dap.fwpkg`）。

使用 **HiSpark BurnTool**（随 HiSpark Studio Tools 提供）将**同一份** `e528h-near-dap.fwpkg` 分别烧入两块 E528H-WS63：
1. 芯片选择 `WS63`，一次连接一块板以确认实际串口号；
2. 勾选 `Auto burn` 和 `Auto disconnect`，波特率 `115200`，`Force Read Time` 设为 `10 ms`；
3. 点击 `Connect` 后按一下板载 `RST` 键，等待出现 `All images burn successfully`；
4. 烧录完成后关闭 BurnTool 释放串口。

### 网页烧录（GitHub Pages）

在桌面版 Chrome 或 Edge 打开本仓库的 GitHub Pages 网站。选择发布版或本地的 `e528h-near-dap.fwpkg`，点击「选择串口并烧录」，选中开发板的 USB-SERIAL 串口。页面识别到正在运行的 Near-DAP 时会尝试软件复位。页面提示等待下载模式时，保持页面在前台并按一下板载 `RST`。网页烧录适用于已有兼容启动分区的 E528H-WS63。空片或整片擦除后的板子需先用官方工具恢复匹配的完整固件。

网页以 `115200` 完成握手并加载 LoaderBoot，再从 `2000000` 开始探测应用固件的烧录速率。验证失败时会降档。重开串口若使开发板复位，页面会重新加载 LoaderBoot，以 `115200` 完成烧录。进度区会显示实际使用的波特率。

维护者可在 GitHub 仓库的 **Settings → Pages** 将发布来源设为 **GitHub Actions**，然后从默认分支运行 **Deploy Near-DAP Web Flasher**。工作流会从最新的正式 Release 取 `e528h-near-dap.fwpkg`，用同一 Release 的 `SHA256SUMS.txt` 校验后随网页部署。正式 Release 发布时会触发刷新。没有齐全的发布附件时，页面仍支持本地文件。

Windows 上可通过本机烧录页在串口保持打开时切换波特率，避免部分 USB 串口在浏览器重开串口时触发板载复位。请在仓库根目录运行以下命令，把 `COM17` 换成开发板对应的串口，然后打开 [本机烧录页](http://127.0.0.1:8000/)。

```powershell
python .\tools\serve_web_flasher.py --serial-port COM17
```

---

## 使用方式

同一块板的 SWD 会话按**有线 > 星闪 > Wi-Fi**分配。高优先级会话接管时，固件等当前 SWD 命令结束，或先停止低优先级推流，再重新配置 SWD。原会话恢复使用时需要重新连接或启动采样。AT 查询、串口 `PING` 和 `DAP_Info` 可用于查看状态。有线模式以串口上的本地 SWD 请求为准，Type-C 供电本身不占用 SWD。

| 板载 WS2812 | 绿色 | 蓝色 | 琥珀色 |
| --- | --- | --- | --- |
| 当前模式 | 有线 | 星闪 | Wi-Fi |

空闲时常亮，无可用会话或无线链路时熄灭。普通 CMSIS-DAP 读写约 1 Hz 慢闪，支持后端标记的 EmberProbe 或板端自主采样约 4 Hz 快闪。

### 方式一：Windows 端枚举为标准 USB CMSIS-DAP（推荐）

#### 1. 一次性安装 `usbip-win2`

`usbip-win2` 提供微软签名驱动（无需关闭安全启动或开启测试签名模式）：

```powershell
winget install vadimgrn.usbip-win2
```

也可从 [vadimgrn/usbip-win2 Releases](https://github.com/vadimgrn/usbip-win2/releases) 下载安装包。

#### 2. 一键启动并挂接虚拟 USB CMSIS-DAP

在仓库根目录执行（将 `COMx` 替换为接电脑那块 E528H 的实际串口）：

```powershell
.\tools\start_virtual_dap.ps1 -Port COMx
```

脚本会自动：
1. 将电脑端 E528H 切换为星闪 `HOST` 角色并自动连接目标端；
2. 升级串口为高速二进制模式并在本地启动 USB/IP 服务端（`127.0.0.1:3240`，默认暴露 **CMSIS-DAP v2 WinUSB**）及 OpenOCD TCP 桥（`127.0.0.1:4441`）；
3. 调用 `usbip.exe attach -r 127.0.0.1 -b 1-1` 将设备挂接到 Windows。

此时 Keil MDK、pyOCD、probe-rs、EmberProbe 及**任意标准版本 OpenOCD** 均可直接枚举到 **`Near-DAP CMSIS-DAP`**：

```powershell
openocd -f .\tools\e528h-cmsis-dap-usb.cfg -f target/stm32h7x.cfg
```

常用参数：
- 旧版工具仅支持 CMSIS-DAP v1（HID 64B）：`.\tools\start_virtual_dap.ps1 -Port COMx -Protocol hid`
- 单板有线 SWD 模式（默认 2 Mbps，同时支持 OpenOCD USB/IP + TCP 采样与本地 `127.0.0.1:4441` 高速自主流采样）：`.\tools\start_virtual_dap.ps1 -Port COMx -Wired`
- 有线直连高速自主流基准测试：`python .\tools\benchmark_stream.py --port COMx --wired`（或通过已启动的本地桥接：`python .\tools\benchmark_stream.py --tcp-host 127.0.0.1 --tcp-port 4441`）
- 自定义高速波特率、星闪连接间隔与固定对端 MAC（`0x0C` = `1.50 ms`，`0x10` = `2.00 ms`，`-HighBaud 0` 回退 115200 AT）：
  ```powershell
  .\tools\start_virtual_dap.ps1 -Port COMx -HighBaud 921600 -SleInterval 0x0C -Peer <目标板MAC> -PeerSave
  ```
- 按 `Ctrl+C` 退出时会自动 `usbip detach`、恢复板端 115200 AT 模式并释放目标 SWD 引脚。

> **关于 USB VID/PID**：公开仓库后将在 [pid.codes](https://pid.codes/) 申请专属 PID；在此之前默认使用 pid.codes 官方测试号段 **`VID=0x1209 / PID=0x0001`**（支持 `--vid` / `--pid` 覆写），请勿将测试号段用于量产销售硬件。

---

### 方式二：单板 Wi-Fi DAP（支持虚拟 USB/IP v2 与 OpenOCD TCP）

将接有目标 MCU 的 E528H-WS63 接入电脑串口，配置 2.4 GHz WPA2-PSK 局域网参数（凭据仅存 RAM、单 IPv4 白名单、TCP 明文传输，安全边界见 [SECURITY.md](SECURITY.md)）：

```powershell
# 将 COMx 与 <pc-lan-ipv4> 替换为实际串口和电脑的局域网 IPv4 地址
$probe = .\tools\configure_wifi_dap.ps1 -Port COMx -ClientIPv4 <pc-lan-ipv4>
$probe
```

返回 `READY` 后，可任选以下两种连接方式：
- **映射为 Windows 虚拟 USB CMSIS-DAP v2（支持 6 级流水线）**：
  ```powershell
  .\tools\start_virtual_dap.ps1 -WifiHost $probe.IPv4
  ```
- **直接用支持 `cmsis-dap tcp` 的 OpenOCD 连接**：
  ```powershell
  openocd -f .\tools\e528h-cmsis-dap-tcp.cfg -c "cmsis-dap tcp host $($probe.IPv4)" -f target/stm32h7x.cfg
  ```

可查询 Wi-Fi DAP 状态或停止服务。停止命令会清除 Near-DAP 的已配置密钥，其他内存副本的保留时间见 [SECURITY.md](SECURITY.md)。

```powershell
.\tools\configure_wifi_dap.ps1 -Port COMx -Action Status
.\tools\configure_wifi_dap.ps1 -Port COMx -Action Stop
```

性能基准测量（单请求或 6 级批量流水）：

```powershell
python .\tools\benchmark_dap.py --host $probe.IPv4 --swd-khz 1000 --samples 200
python .\tools\benchmark_dap.py --host $probe.IPv4 --swd-khz 1000 --samples 200 --window 6
```

如果经 OpenWrt 路由器 SSH 转发访问探针，建议使用非交互远端会话 `ssh -T -L 127.0.0.1:4442:<probe-ip>:4441 <router-ssh-host> 'cat >/dev/null'` 以消除 Windows `ssh -N` 带来的约 30 ms 额外间隔，详见 [docs/wifi-latency-analysis.md](docs/wifi-latency-analysis.md)。

---

### 方式三：角色管理与传统 OpenOCD TCP 桥接

三块及以上板卡共用星闪环境时，先分别用 `-RoleAction Status`（`AT+E5ROLE?`）读取主机板与目标板的 `LOCAL_MAC`，再在**两端双向固定对端 MAC**：主机板绑定目标板 MAC，目标板绑定主机板 MAC。已绑定的目标板会在广播中携带允许的主机提示并拒绝其他主机连入；同时主机端支持 `-RoleAction Scan`（`AT+E5SCAN?`）查看附近可见目标板。

```powershell
# 查看当前启动模式、运行角色、星闪状态与本机/对端 MAC
.\tools\dap_bridge.ps1 -Port COMx -RoleAction Status

# 将角色持久化到 WS63 NV (0x5280)，或恢复 AUTO 自动模式
.\tools\dap_bridge.ps1 -Port COMx -RoleAction HostSave
.\tools\dap_bridge.ps1 -Port COMy -RoleAction TargetSave
.\tools\dap_bridge.ps1 -Port COMx -RoleAction AutoSave

# 多板环境双向绑定（HOST <-> TARGET）
.\tools\dap_bridge.ps1 -Port COMx -RoleAction PeerSet -Peer <目标板MAC> -PeerSave
.\tools\dap_bridge.ps1 -Port COMy -RoleAction PeerSet -Peer <主机板MAC> -PeerSave
.\tools\dap_bridge.ps1 -Port COMx -RoleAction PeerStatus
.\tools\dap_bridge.ps1 -Port COMx -RoleAction PeerAnySave

# 查看主机板最近扫描到的附近 Near-DAP 目标板
.\tools\dap_bridge.ps1 -Port COMx -RoleAction Scan

# 清除配对密钥重新配对
.\tools\dap_bridge.ps1 -Port COMx -RoleAction Unpair

# 单独使用传统 115200 AT TCP 桥接及目标 DPIDR 探测
.\tools\dap_bridge.ps1 -Port COMx -Wireless -CheckTarget -SpeedKHz 100
.\tools\dap_bridge.ps1 -Port COMx -Wireless
```

完整 AT 命令表与二进制帧协议定义见 [docs/protocol.md](docs/protocol.md)。

---

## 从源码构建

### 依赖项
- 支持外置工程的 **WS63 FBB SDK**：[`https://gitcode.com/HiSpark/fbb_ws63`](https://gitcode.com/HiSpark/fbb_ws63)
  - 已验证 SDK Commit：`aef5aca168ea0c067729dc66277c740827dd04c9`（2026-11-24）
  - 提示：[`source/e528h_dap/e528h_dap_wifi.c`](source/e528h_dap/e528h_dap_wifi.c) 使用了带 `_Static_assert` 校验的 WS63 Wi-Fi HMAC/DMAC 低延迟发包钩子，[`e528h_dap_sle.c`](source/e528h_dap/e528h_dap_sle.c) 引用了 `gle_tx_acb_data_num_get`。如上游 SDK 内部 ABI 变动，请锁定到上述已验证 Commit。
- **HiSpark Studio Tools**（内置 RISC-V GCC / Ninja / Python），或自行在 `PATH` 中配置兼容工具链、CMake 与 Ninja。

### 编译命令

将 `fbb_ws63` 放在本仓库同级目录（或通过环境变量 `FBB_SDK_DIR` / `-SdkDir` 指定其 `src` 目录），如 HiSpark Tools 安装在非默认位置请设置 `HISPARK_TOOL_PATH` 或传入 `-HiSparkToolPath`：

```powershell
.\build.ps1
# 或显式指定路径：
.\build.ps1 -SdkDir C:\path\to\fbb_ws63\src -HiSparkToolPath C:\path\to\HiSparkStudioTools
```

编译产物输出至 `build\unified\e528h-near-dap.fwpkg`。

---

## 测试与本地安装

离线运行全套协议、描述符、安全与并发自动化单元测试（无需硬件）：

```powershell
python -m unittest discover -s tests -v
```

可选以可编辑模式安装主机包，直接获得 `near-dap` 与 `near-dap-bench` 命令：

```powershell
pip install --no-build-isolation --no-deps -e .
near-dap --mock --verbose
```

---

## 安全说明

Near-DAP 面向本机回环和受信任局域网的嵌入式开发调试场景，使用前请阅读 [SECURITY.md](SECURITY.md) 中的威胁模型与加固建议。

---

## 许可证与第三方声明

- 本项目自研代码采用 **GNU General Public License v3.0 or later**（[`LICENSE`](LICENSE)）开源，并附带依据 GPLv3 第 7 条授予的 **WS63 SDK 链接例外**（[`LICENSE-EXCEPTION`](LICENSE-EXCEPTION)）。
- [`source/e528h_dap/cmsis_dap/`](source/e528h_dap/cmsis_dap/) 下的 **Arm CMSIS-DAP v2.1.2** 归 ARM Limited 所有，沿用 **Apache-2.0** 协议（[`source/e528h_dap/cmsis_dap/LICENSE`](source/e528h_dap/cmsis_dap/LICENSE)），本仓库对其所做的局部适配修改已在文件头及 [`NOTICE`](NOTICE) 中按 Apache-2.0 第 4(b) 条注明。
- 链接 `fbb_ws63` 编译出的 `.fwpkg` 固件包含上游 SDK 中的多类第三方与厂商库，二次分发预编译固件前请遵守 [`NOTICE`](NOTICE) 及上游 SDK 的许可条款。
