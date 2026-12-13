# Near-DAP · E528H-WS63 无线星闪 CMSIS-DAP 高速调试探针

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
[![CMSIS-DAP](https://img.shields.io/badge/CMSIS--DAP-v2.1.2-brightgreen.svg)](source/e528h_dap/cmsis_dap/LICENSE)
[![Python](https://img.shields.io/badge/Python-3.8%2B%20零第三方依赖-informational.svg)](pyproject.toml)

**Near-DAP** 可以把 1 块或 2 块 **E528H-WS63** 开发板变成无线（**星闪 SLE / Wi-Fi**）或**有线** **CMSIS-DAP** 调试探针。推荐搭配 **[EmberProbe](https://bakesheep.github.io/EmberProbe-MCU-Flash-Debug/)**（VS Code 扩展）作为上位机进行烧录、断点调试与实时变量波形观测，同时兼容 Keil MDK、OpenOCD、pyOCD、probe-rs 等常见调试工具。

---

      值得注意的是，当前Near-DAP仍然处于开发过程中，部分能力还未接入EmberProbe上位机，若使用过程中遇到了已实现功能中的bug，欢迎提交issues。

## 三种使用模式

| 模式 | 所需硬件 | 适用场景 | 支持系统 |
| --- | --- | --- | --- |
| **双板星闪无线（推荐）** | 2 块 E528H-WS63（1 块接电脑 + 1 块接目标板） | 无需 Wi-Fi 路由器，低延迟、即插即用，适合日常桌面与无线调试 | Windows 10/11 |
| **单板 Wi-Fi 无线** | 1 块 E528H-WS63（接目标板并连入 2.4 GHz Wi-Fi） | 适合远距离、跨房间调试，或在 macOS / Linux 下使用 | Windows / Linux / macOS |
| **单板有线直连** | 1 块 E528H-WS63（同时接电脑与目标板） | 只需一块板，一根 USB 线直连目标板调试 | Windows 10/11 |

```mermaid
flowchart LR
    IDE["推荐上位机: EmberProbe (VS Code)\n也兼容 Keil / OpenOCD / pyOCD / probe-rs"]
    PC["主机端 E528H-WS63\n(USB-C 接电脑)"]
    TGT["目标端 E528H-WS63\n(接目标芯片)"]
    MCU["目标 MCU\n(SWD 接口)"]

    IDE -->|"双板星闪模式"| PC
    PC <-->|"星闪无线连接（免路由）"| TGT
    IDE -.->|"单板 Wi-Fi 模式"| TGT
    IDE -.->|"单板有线模式"| TGT
    TGT <-->|"SWCLK / SWDIO / GND"| MCU
```

## STM32H750 有线开发基线（Fast-R4）

2026-12-12 在同一块 E528H 和同一块 STM32H750 上对照测试。采用 **Fast-R4**，保留 IO12（SWCLK）和 RX1（SWDIO），关闭 Turbo，在读取 SWDIO 前增加 4 个 NOP。D5 仅用于故障诊断。

| DPIDR 读取测试 | Fast-R4 | D5 |
| --- | ---: | ---: |
| 标准读取正确次数 | 11500/11500 | 11500/11500 |
| 原始帧校验通过次数 | 1000/1000 | 1000/1000 |
| 重连后读取正确次数 | 100/100 | 100/100 |
| 首轮完整返回且逐字正确的块数 | 1600/1600 | 1599/1600 |
| 8 MHz 请求档满包吞吐量中位数 | 106.15 KiB/s | 45.05 KiB/s |

在 500 kHz、2 MHz、4 MHz 和 8 MHz 四个请求档下，每轮分别测试 16 字和 128 字的块读取。Fast-R4 追加一轮后累计通过 3200/3200 块，230400 个字均为 `0x6BA02477`。D5 在 500 kHz 的一次 128 字请求中返回 36 个字后报错 `0x08`。

在仓库根目录用 PowerShell 复测满包吞吐量。串口为 2 Mbps，窗口为 1，每个 1024 字节响应含 255 个数据字。取三轮 `dpidr_block.swd_KiB_per_s` 的中位数。

```powershell
$port = Read-Host '有线探针串口'
1..3 | ForEach-Object {
    python tools/benchmark_dap.py --serial-port $port --swd-khz 8000 --samples 120 --warmup 12
}
```

以上频率为软件请求值，实际 SWCLK 未用仪器测量。这组数据仅覆盖 H750 有线 DPIDR 读取，F407 兼容性、无线传输和 Flash 烧录仍需单独验证。

## 历史性能数据（星闪 SLE 无线模式）

以下数据均在 STM32H750（双板星闪 PHY=4M / MCS=10 / 2 Mbps UART）实板环境下测得：

- 板载硬件流相比传统轮询提速超 100 倍：传统主机轮询受限于 4.00 ms 无线往返周期仅约 245–247 Hz；启用 Near-DAP 板载硬件定时器自主流采样后，单 u32 变量端到端可达 25.8 kHz（32 kHz 设定），SLE 4M 空口物理载荷可达 256.3 KiB/s（受 2 Mbps UART 限制）。
- 1–48 路 u32 自主并发采样实测（8 / 12 MHz SWD）：

| u32 变量数 | 连续地址 E2E 实测 | 离散地址 E2E 实测 | 净吞吐 / 总采样点数 | 说明 |
|---:|---|---|---|---|
| 1 路 | 25,815 Hz *(26.7 kHz 板端)* | 同左 | 154.4 KiB/s · 25.8k 点/秒 | 16 kHz 零丢包实测 13,987 Hz；EmberProbe 25k 档 21.4 kHz |
| 4 路 | 9,331 Hz *(零丢包 8,683 Hz)* | 9,084 Hz *(零丢包 8,559 Hz)* | 167.4 KiB/s · 37.3k 点/秒 | 8 MHz / 12 MHz 下均可正常启停并接近串口带宽上限 |
| 8 路 | 4,987 Hz | 4,913 Hz | 169.0 KiB/s · 39.9k 点/秒 | 12 MHz SWD 下 3.5 s 全零丢包零错帧跑满串口瓶颈 |
| 16 路 | 2,596 Hz *(1452 B 批包)* | 2,516 Hz | 170.2 KiB/s · 41.5k 点/秒 | 连续与离散均可完全打满 2 Mbps 串口天花板（零丢包） |
| 48 路 | 864.2 Hz *(1452 B 批包)* | 864.8 Hz *(1452 B 批包)* | 166.7 KiB/s · 41.5k 点/秒 | 满 48 槽硬件流，连续/离散均 0 Overrun、零丢包 |

- 星闪无线 OpenOCD 烧录与校验（STM32H750 105,764 B / 103.3 KiB 全流程 erase + program + verify + reset）：
  - Near-dap/host (8 MHz SWD, 4.00 ms SLE)：全流程仅 8.05–8.07 s。
  - EmberProbe (8 MHz SWD, 4.00 ms SLE)：全流程 8.77–8.98 s 。

> 完整对比矩阵、高频停流测试与分段分析见 [实测性能基准报告 (2026-12-10)](docs/sle-benchmark-2026-12-10.md)。

---

## 第一步：烧录 Near-DAP 固件

拿到开发板后，先将 Near-DAP 统一固件刷入你的 E528H-WS63。如果使用双板星闪模式，两块开发板烧录**同一份**固件即可。

**固件版本选择：**
- **新开发板 / 出厂 AT 固件 / 整片擦除恢复**：使用完整固件 `e528h-near-dap-all.fwpkg`（包含引导、应用与初始配置）。
- **老版本 Near-DAP 升级**：使用升级固件 `e528h-near-dap.fwpkg`（仅更新应用，保留已保存的星闪配对与 Wi-Fi 配置）。

### 方法 A：网页烧录（推荐）

支持桌面版 **Chrome** 或 **Edge** 浏览器，无论是全新开发板还是已刷过 Near-DAP 的开发板都可直接在网页端完成烧录：

1. 打开 **[Near-DAP 网页烧录台](https://bakesheep.github.io/Near-DAP/)**。
2. 在发行版页面选择 **「首次安装 · 完整固件」**（新板必选）或 **「仅升级应用 · 保留配置」**，也可直接将本地 `.fwpkg` 文件拖入页面。
3. 一次插上一块开发板，点击 **「选择串口并烧录」** 并选中对应的 USB 串口。
4. 如果页面提示等待进入下载模式，保持页面在前台并按一下板载 **`RST`** 按键即可自动完成烧录（已刷入 Near-DAP 的开发板会自动尝试软复位）。


### 方法 B：使用官方 HiSpark BurnTool

如果你更习惯官方桌面工具，也可以从仓库 **Releases** 页面下载 `.fwpkg` 后使用 BurnTool 烧录：

1. 打开 **HiSpark BurnTool**（随 HiSpark Studio Tools 提供），芯片选择 **`WS63`**，每次只连接一块开发板以确认串口号。
2. 勾选 `Auto burn` 和 `Auto disconnect`，波特率选择 `115200`，`Force Read Time` 设为 `10 ms`。
3. 导入 `e528h-near-dap-all.fwpkg`（首次烧录）或 `e528h-near-dap.fwpkg`（仅升级应用），点击 `Connect` 后按一下板载 `RST` 键，等待提示 `All images burn successfully`。
4. 烧录完成后**关闭 BurnTool** 以释放串口。

---

## 第二步：使用教程

### 1. 硬件接线

用杜邦线将目标端 **E528H-WS63** 与你的目标芯片连接（共 3 根线）：

| E528H-WS63（目标端） | 目标 MCU（SWD，3.3 V 电平） |
| --- | --- |
| `IO12` | `SWCLK` |
| `RX1` | `SWDIO` |
| `GND` | `GND` |

> USB-C 接口朝下时，这 3 个焊盘位于板子右侧从上往下第 5 至第 7 个孔（`GND` 紧邻 `IO12` 上方）。

![E528H-WS63 正面俯视图，右侧标出了 GND、SWCLK（IO12）和 SWDIO（RX1）](docs/images/e528h-ws63-swd-pinout.png)

**接线注意事项：**
- **留空 `TX1`**：`RX1` 正下方的 `TX1` 引脚不要接任何线或外部电压，以免在断电时发生倒灌。
- **独立供电**：目标板与 E528H-WS63 各自独立供电即可，SWD 信号为 **3.3 V 电平**。
- **可选复位引脚**：常规三线调试无需连接复位脚；如果你的目标芯片需要硬件复位，可将 `IO13` 接到目标芯片的 `nRESET`。

---

### 2. 启动调试探针（三选一）

以下命令均在仓库根目录的 PowerShell 终端中执行，请将 `COMx` 替换为你电脑上实际识别到的串口号（可在设备管理器中查看）。

#### 方式一：双板星闪无线调试（推荐）

1. **首次使用安装虚拟 USB 驱动（仅需一次）**：Windows 需安装微软签名的 [`usbip-win2`](https://github.com/vadimgrn/usbip-win2/releases) 驱动：
   ```powershell
   winget install vadimgrn.usbip-win2
   ```
2. **插上主机端开发板并启动探针**（未接目标板的那块 E528H-WS63 插到电脑 USB-C 口）：
   ```powershell
   .\tools\start_virtual_dap.ps1 -Port COMx
   ```
   脚本会自动配对连接目标端开发板，并在系统中枚举出一个标准 USB 调试器 **`Near-DAP CMSIS-DAP`**。调试完成后按 **`Ctrl+C`** 即可安全退出并释放连接。

#### 方式二：单板有线调试

如果手头只有一块 E528H-WS63，且板子离电脑很近，先完成上方首次驱动安装，然后加上 `-Wired` 启动即可：

```powershell
.\tools\start_virtual_dap.ps1 -Port COMx -Wired
```

#### 方式三：单板 Wi-Fi 无线调试

1. **通过 USB-C 为开发板配网**：将接好目标芯片的 E528H-WS63 临时插到电脑，执行以下命令（`<你的电脑局域网IP>` 填调试电脑的 IPv4 地址，运行后会提示输入 2.4 GHz Wi-Fi 名称和密码）：
   ```powershell
   $probe = .\tools\configure_wifi_dap.ps1 -Port COMx -ClientIPv4 <你的电脑局域网IP>
   $probe
   ```
   > 出于安全考虑，探针只允许该局域网 IP 的电脑连接。默认配置断电不保存 Wi-Fi 密码；如果希望以后上电自动连回同一个 Wi-Fi，可在命令末尾加上 `-Save`。
2. **拔掉电脑 USB 线，映射为本机虚拟探针**：看到 `State: READY` 后即可拔掉电脑与开发板之间的 USB 线（只需保持开发板供电），在 Windows 上运行：
   ```powershell
   .\tools\start_virtual_dap.ps1 -WifiHost $probe.IPv4
   ```
   > 如在新终端中启动，可将 `$probe.IPv4` 替换为探针的实际 IP 地址（如 `192.168.1.50`）。Linux / macOS 用户可不运行此脚本，直接在下方的上位机中通过 Wi-Fi TCP 地址连接探针。
3. **常用 Wi-Fi 管理命令**：
   ```powershell
   # 查看当前 Wi-Fi 连接状态与 IP 地址
   .\tools\configure_wifi_dap.ps1 -Port COMx -Action Status

   # 在局域网内搜索已就绪（或开启了断电自动重连）的探针
   .\tools\configure_wifi_dap.ps1 -Action Discover

   # 停止 Wi-Fi 调试并清除已保存的 Wi-Fi 密码
   .\tools\configure_wifi_dap.ps1 -Port COMx -Action Stop
   ```

---

### 3. 连接上位机（推荐 EmberProbe）

推荐配合 **[EmberProbe](https://bakesheep.github.io/EmberProbe-MCU-Flash-Debug/)** 上位机使用 Near-DAP。EmberProbe 是一款开源免费的 VS Code 嵌入式调试扩展（[VS Code Marketplace 安装](https://marketplace.visualstudio.com/items?itemName=BakeSheep.emberprobe) · [GitHub](https://github.com/BakeSheep/EmberProbe-MCU-Flash-Debug)），内置 OpenOCD，提供**一键自动配置、ELF 烧录、断点单步调试、运行期实时变量与多通道波形观测、变量在线改写、外设寄存器查看**等完整功能。

#### 在 EmberProbe 中使用（推荐）

1. 在 VS Code 扩展商店搜索安装 **EmberProbe**（`BakeSheep.emberprobe`），打开你的 MCU 工程工作区。
2. 启动好上一步的 Near-DAP 探针后，在 VS Code 侧栏展开 EmberProbe 的 **「MCU 配置」**，点击 **「自动检测配置」**：
   - EmberProbe 会自动匹配工程中的 `*.elf` 固件、MCU 目标以及已枚举的 **`Near-DAP CMSIS-DAP`** 探针。
   - 如果电脑同时插着多台调试器，在 **「已连接调试器」** 列表中点选 `Near-DAP CMSIS-DAP` 即可锁定。
3. **Wi-Fi 直连用户（未运行 `start_virtual_dap.ps1` 时）**：在 EmberProbe **「手动配置 → 选择调试器」** 中选用 [tools/e528h-cmsis-dap-tcp.cfg](tools/e528h-cmsis-dap-tcp.cfg)（使用前将其中的 `cmsis-dap tcp host` 地址改为你探针的局域网 IP）。
4. 配置完成后，直接点击侧栏按钮即可开始 **烧录固件**、**启动调试** 或打开 **实时变量监控 / 波形图**。

#### 其他兼容上位机（可选）

如果习惯使用其他开发工具，Near-DAP 也原生兼容：
- **Keil MDK / pyOCD / probe-rs**：在调试器设置中直接选择 `CMSIS-DAP`（`Near-DAP CMSIS-DAP`）。
- **OpenOCD 命令行**：
  - 虚拟 USB 模式（星闪 / 有线 / Wi-Fi 映射）：
    ```powershell
    openocd -f .\tools\e528h-cmsis-dap-usb.cfg -f target/stm32h7x.cfg
    ```
  - Wi-Fi TCP 直连模式（支持 `cmsis-dap tcp` 的 OpenOCD，将 `<探针IP>` 替换为实际 IP）：
    ```powershell
    openocd -f .\tools\e528h-cmsis-dap-tcp.cfg -c "cmsis-dap tcp host <探针IP>" -f target/stm32h7x.cfg
    ```

---

## 板载指示灯说明

开发板正中的 RGB 灯会实时反映当前工作模式与通信状态：

| 灯光颜色 | 含义 |
| --- | --- |
| **绿色** | 正在使用**有线模式** |
| **蓝色** | 正在使用**星闪无线模式**（极慢呼吸 = 等待配对；双闪 = 连接中；柔和呼吸 = 已连上就绪） |
| **琥珀色** | 正在使用**Wi-Fi 模式**（中速呼吸 = 配网/获取 IP 中；柔和呼吸 = 已就绪） |
| **红色双闪** | Wi-Fi 连接异常，或拦截了未授权 IP 的连接请求 |
| **白色快闪** | 正在响应闪灯定位（用于快速分辨手头多块开发板） |

**闪烁节奏说明**：
- **柔和呼吸**：已就绪待机。
- **慢速闪烁（约 1 Hz）**：正常读写、单步、烧录等常规调试中。
- **快速闪烁 / 高亮常亮**：高速变量采集推流中。

---

## 多板环境与常见操作

### 桌上有好几块板子，分不清 `COMx` 对应哪一块？

运行定位命令，对应串口的那块板子会快闪白灯 3 秒：

```powershell
.\tools\dap_bridge.ps1 -Port COMx -RoleAction Identify
```

### 同一个房间里有多套 Near-DAP，如何防止连错板子？

两块板默认会自动连接信号最强的空闲设备。如果附近同时存在多套 Near-DAP，建议把主机板（`COMx`）和目标板（`COMy`）双向绑定：

```powershell
# 1. 分别查看两块板自身的 MAC 地址（输出中的 local 字段），也可使用 -RoleAction Scan 扫描附近目标板
.\tools\dap_bridge.ps1 -Port COMx -RoleAction Status
.\tools\dap_bridge.ps1 -Port COMy -RoleAction Status

# 2. 互相绑定（重启后依然有效）
.\tools\dap_bridge.ps1 -Port COMx -RoleAction PeerSet -Peer <目标板MAC> -PeerSave
.\tools\dap_bridge.ps1 -Port COMy -RoleAction PeerSet -Peer <主机板MAC> -PeerSave
```

以后如需解除绑定或重新配对，可执行：

```powershell
.\tools\dap_bridge.ps1 -Port COMx -RoleAction PeerAnySave
.\tools\dap_bridge.ps1 -Port COMx -RoleAction Unpair
```

---

## 常见问题

- **启动虚拟 USB 调试器时提示 `usbip attach` 失败？**
  请确认已安装 `usbip-win2`；部分 Windows 环境需要在**管理员权限**打开的 PowerShell 中运行 `start_virtual_dap.ps1`。
- **部分老版本调试软件识别不到 `CMSIS-DAP`？**
  部分仅支持旧版 CMSIS-DAP v1（HID）的工具，可以在启动命令末尾加上 `-Protocol hid`：
  ```powershell
  .\tools\start_virtual_dap.ps1 -Port COMx -Protocol hid
  ```
- **烧录或启动时提示串口打不开 / 被占用？**
  请检查是否还开着 HiSpark BurnTool、串口调试助手或其他占用同一个 `COM` 口的程序。
- **同一块板既插着 USB 线又开着无线，会冲突吗？**
  不会。固件会按 **有线调试 > 星闪 > Wi-Fi** 自动分配使用权，单纯插着 USB-C 线供电不会抢占无线调试。切换连接方式后，在上位机重新连接即可。

---

## 从源码构建（可选）

如果你需要自行编译固件包：

1. 准备 [WS63 FBB SDK](https://gitcode.com/HiSpark/fbb_ws63)（已验证 Commit：`aef5aca168ea0c067729dc66277c740827dd04c9`）和 **HiSpark Studio Tools**。
2. 将 `fbb_ws63` 放在本仓库同级目录（或通过 `-SdkDir` 指定路径），在仓库根目录运行：
   ```powershell
   .\build.ps1
   ```
3. 编译生成的固件位于 `build\unified\e528h-near-dap-all.fwpkg`（完整固件）和 `build\unified\e528h-near-dap.fwpkg`（仅应用升级）。

---

## 延伸阅读

- [实测性能基准报告 (2026-12-10)](docs/sle-benchmark-2026-12-10.md) — 1–48 路星闪采样与 OpenOCD 烧录完整实测数据与分析
- [安全说明与局域网边界](SECURITY.md) — 在公司或公共网络下使用 Wi-Fi / 调试接口前建议阅读
- [通信协议与 AT 指令规范](docs/protocol.md) — 面向二次开发者的底层协议、指令表与工作机制
- [固件架构与扩展开发指南](docs/firmware-architecture.md) — 模块边界、12 任务预算、板级外设/DMA 资源表与扩展接入清单
- [参与贡献与离线测试指南](CONTRIBUTING.md)

---

## 许可证与第三方声明

- 本项目自研代码采用 **GNU General Public License v3.0 or later**（[`LICENSE`](LICENSE)）开源，并附带 **WS63 SDK 链接例外**（[`LICENSE-EXCEPTION`](LICENSE-EXCEPTION)）。
- [`source/e528h_dap/cmsis_dap/`](source/e528h_dap/cmsis_dap/) 下的 Arm CMSIS-DAP 代码遵循 **Apache-2.0** 协议（[`LICENSE`](source/e528h_dap/cmsis_dap/LICENSE)），修改说明见 [`NOTICE`](NOTICE)。
- 二次分发编译后的 `.fwpkg` 固件前，请查阅 [`NOTICE`](NOTICE) 与上游 SDK 的许可条款。
