# Near-DAP · E528H-WS63 无线星闪 CMSIS-DAP 高速调试探针

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
[![CMSIS-DAP](https://img.shields.io/badge/CMSIS--DAP-v2.1.2-brightgreen.svg)](source/e528h_dap/cmsis_dap/LICENSE)
[![Python](https://img.shields.io/badge/Python-3.8%2B%20零第三方依赖-informational.svg)](pyproject.toml)

**Near-DAP** 可以把 1 块或 2 块 **E528H-WS63** 开发板变成无线（**星闪 SLE / Wi-Fi**）或**有线** **CMSIS-DAP** 调试探针。推荐搭配 **[EmberProbe](https://bakesheep.github.io/EmberProbe-MCU-Flash-Debug/)**（VS Code 扩展）作为上位机，**无需安装 `usbip` 驱动或运行桥接脚本即可原生直连**，完整支持 48 路板载硬件自主流采样、高速烧录、断点调试与 RTT 日志；同时也通过虚拟 USB / TCP 兼容 Keil MDK、OpenOCD、pyOCD、probe-rs 等常见调试工具。

---

> 如在使用过程中遇到问题或有功能建议，欢迎提交 [Issues](https://github.com/BakeSheep/Near-DAP/issues)。

## 三种使用模式

| 模式 | 所需硬件 | 适用场景 | 支持系统 |
| --- | --- | --- | --- |
| **双板星闪无线（推荐）** | 2 块 E528H-WS63（1 块接电脑 + 1 块接目标板） | 无需 Wi-Fi 路由器，低延迟、即插即用，适合日常桌面与无线调试 | Windows / Linux（EmberProbe 原生直连）；Windows 10/11（虚拟 USB 模式） |
| **单板 Wi-Fi 无线** | 1 块 E528H-WS63（接目标板并连入 2.4 GHz Wi-Fi） | 适合远距离、跨房间调试，或在 macOS / Linux 下使用 | Windows / Linux / macOS |
| **单板有线直连** | 1 块 E528H-WS63（同时接电脑与目标板） | 只需一块板，一根 USB 线直连目标板调试 | Windows / Linux（EmberProbe 原生直连）；Windows 10/11（虚拟 USB 模式） |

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

## 实测性能基准（三种模式对照）

以下数据在同一块 **STM32H750** 目标板（SWD `8 MHz`，全模式均通过 `500 kHz–12 MHz` 扫频；**USB 有线**、**双板星闪 SLE 近距**与**单板 Wi-Fi 路由器单跳**为 `v0.4.0` 于 `2026-12-20` 实测，Flash 负荷 `103.5 KiB` / `106,000 B`；**双板星闪 SLE 5 m 隔墙**保留 `2026-12-17` 实测基线，Flash 负荷 `101.1 KiB`）上，由统一基准套件 [`tools/benchmark_suite.py`](tools/benchmark_suite.py) 实测取得：

### 核心链路、读写与烧录

| 指标 | USB 有线 | 双板星闪 SLE（近距） | 双板星闪 SLE（5 m 隔墙） | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: | ---: |
| `DAP_Info` RTT P50（w=1） | 2.440 ms | 6.144 ms | 8.745 ms | 3.114 ms |
| 6 级流水 DPIDR 速率（w=6） | 1,629.19 req/s | 333.92 req/s | 249.35 req/s | 1,518.75 req/s |
| 满包块读吞吐（w=1 / w=6） | 97.49 / 147.54 KiB/s | 59.56 / 127.63 KiB/s | 40.05 / 87.38 KiB/s | 173.00 / 255.04 KiB/s |
| 64 KiB SRAM 写 / 读（0 差错） | 109.84 / 163.15 KiB/s | 139.66 / 148.10 KiB/s | 135.50 / 136.48 KiB/s | 173.99 / 171.18 KiB/s |
| Flash 镜像读回校验（SHA-256） | 57.1–59.8 KiB/s · 3/3 PASS | 41.1–41.4 KiB/s · 3/3 PASS | 32.3 / 108.3 KiB/s · PASS | 174.67 KiB/s · 3/3 PASS |
| OpenOCD 全流程烧录（8 MHz） | 3.575 s（28.95 KiB/s） | 4.401 s（1.5 ms, `win=3`） | 6.397 s（默认）/ 4.971 s（`win=3`） | 4.565 s（SSH 隧道） |
| EmberProbe 端到端烧录 | 3.490 s · PASS | 4.415 s（`win=3`）· PASS | 6.495 s（默认）/ 4.930 s（`win=3`） | 4.748 s · PASS |
| 目标复位自恢复（10/10） | 均 23.41 ms | 均 22.66 ms | 均 36.04 ms | 均 24.30 ms |
| 45 s 高负载采样烤机（8 路） | 7.425 MiB（168.92 KiB/s） | 7.181 MiB（163.35 KiB/s） | 3.744 MiB（84.94 KiB/s） | 8.352 MiB（189.97 KiB/s） |

### 1–48 路板载硬件自主流实时采样

| 采样场景（`u32` 变量） | USB 有线 | 双板星闪 SLE（近距） | 双板星闪 SLE（5 m 隔墙） | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: | ---: |
| 传统轮询基线（pipe6 单路） | 3,564.9 Hz | 503.2 Hz | 431.9 Hz | 1,474.2 Hz |
| **1 路峰值**（相对轮询提速） | **28,694.3 Hz** *(8.05×)* | **25,160.9 Hz** *(50.00×)* | **19,967.7 Hz** *(46.24×)* | **25,167.7 Hz** *(17.07×)* |
| **4 路**（连续 / 离散） | 9,702.0 / 9,276.2 Hz | 9,289.6 / 8,586.3 Hz | 5,783.5 / 6,107.8 Hz | **9,710.1** / 6,919.3 Hz |
| **8 路**（连续 / 离散） | 5,152.0 / 5,012.5 Hz | 4,990.6 / 4,601.8 Hz | 3,915.7 / 3,214.4 Hz | **6,906.3** / 3,822.3 Hz |
| **16 路**（连续 / 离散） | 2,608.7 / 2,530.0 Hz | 2,582.6 / 2,475.4 Hz | 2,091.3 / 1,483.3 Hz | **3,475.6** / 1,998.7 Hz |
| **48 路**（连续 / 离散） | 866.8 / 865.9 Hz | 865.1 / 856.8 Hz | 643.2 / 485.2 Hz | **1,276.6** / 690.4 Hz |
| 纯链路合成极限（synthetic） | E2E 175.06 KiB/s | 空口 262.19 · E2E 169.02 KiB/s | 空口 76.50 · E2E 81.69 KiB/s | E2E **767.22 KiB/s** |

- **EmberProbe 端到端 Unlimited 采样**：USB 有线、星闪 SLE 近距与 Wi-Fi 均通过 9/9 全矩阵实测（1 路实测 `23.74 kHz` 有线 / `20.55 kHz` 星闪 / `21.11 kHz` Wi-Fi；48 路连续实测 `865.8 Hz` 有线 / `864.0 Hz` 星闪 / `925.6 Hz` Wi-Fi，星闪与 Wi-Fi 全矩阵 0 CRC 错、0 缺口），5 m 隔墙（`-79 ~ -84 dBm`）下单路达 `12.99 kHz`、8 路离散达 `3.19 kHz`。
- **在线改参不停流（`MEM_OP` 50 次写读校验）**：全模式一致率均为 `50/50`，写/读 P50 分别为 `2.93/2.96 ms`（有线，`gaps=0`）、`8.39/7.96 ms`（星闪近距，`gaps=0`）、`18.05/19.87 ms`（星闪 5 m 隔墙，`gaps=0`）、`4.33/4.53 ms`（Wi-Fi）。

> 完整分段烧录数据、5 m 隔墙可持续零丢包工作点、EmberProbe 全矩阵与复测命令见 [三模式统一基准测试报告 (2026-12-20)](docs/benchmark-report.md)。以上 SWD 频率为软件请求值，测试对象为 STM32H750。

---

## 第一步：烧录 Near-DAP 固件

拿到开发板后，先将 Near-DAP 统一固件刷入你的 E528H-WS63。如果使用双板星闪模式，两块开发板烧录**同一份**固件即可。

**固件版本选择：**
- **新开发板 / 出厂 AT 固件 / 整片擦除恢复**：使用完整固件 `e528h-near-dap-all.fwpkg`（包含引导、应用与初始配置）。
- **老版本 Near-DAP 升级**：使用升级固件 `e528h-near-dap.fwpkg`（仅更新应用，保留已保存的星闪配对与 Wi-Fi 配置）。

新板默认进入 **`WIRED`（有线模式）**。可通过板载 **`BOOT`** 按键随时切换模式：**长按 1.5 s** 强制进入有线模式（`WIRED`），**双击**切换星闪模式（`SLE`），**三击**切换 Wi-Fi 模式（`WIFI`，需先完成配网）；也可通过 EmberProbe 或 `.\tools\dap_bridge.ps1 -Port COMx -RoleAction Sle` 配置。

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

## 第二步：硬件接线

用杜邦线将目标端 **E528H-WS63** 与你的目标芯片连接（SWD 调试 3 根线；如需串口透传额外接 2 根线）：

| E528H-WS63（目标端） | 目标 MCU（3.3 V 电平） | 用途 |
| --- | --- | --- |
| `IO12` | `SWCLK` | SWD 时钟 |
| `RX1` | `SWDIO` | SWD 数据 |
| `GND` | `GND` | 共地 |
| `IO07`（`UART2_RXD`，可选） | 目标 `TX` | 串口透传接收（115200 8N1） |
| `IO08`（`UART2_TXD`，可选） | 目标 `RX` | 串口透传发送（115200 8N1） |

> USB-C 接口朝下时，SWD 3 个焊盘位于板子右侧从上往下第 5 至第 7 个孔（`GND` 紧邻 `IO12` 上方）；`IO07` / `IO08` 位于右侧偏下第 12、13 个孔，与 SWD 引脚完全独立，可同时接线无需拔插。

![E528H-WS63 正面俯视图，右侧标出了 GND、SWCLK（IO12）和 SWDIO（RX1）](docs/images/e528h-ws63-swd-pinout.png)

**接线与串口透传说明：**
- **留空 `TX1`**：`RX1` 正下方的 `TX1` 引脚不要接任何线或外部电压，以免在断电时发生倒灌。
- **独立供电**：目标板与 E528H-WS63 各自独立供电即可，SWD 与串口信号均为 **3.3 V 电平**。
- **可选复位引脚**：常规三线调试无需连接复位脚；如果你的目标芯片需要硬件复位，可将 `IO13` 接到目标芯片的 `nRESET`。
- **免切换串口透传（有线 / 星闪双模式）**：在 `WIRED` 或已配对的 `SLE` 模式下，只要未进行 SWD 调试/采样，直接用任意串口调试助手以 **`115200 8N1`** 打开电脑上的 Near-DAP `COM` 口即可双向收发目标板 `IO07`/`IO08` 串口数据；当 EmberProbe、烧录台或其他调试工具发起调试时会自动静音暂停串口透传，调试结束后自动恢复（`WIFI` 模式下不启用串口透传）。

---

## 第三步：在 EmberProbe 上位机中使用（推荐，免 USB/IP）

推荐优先搭配 **[EmberProbe](https://bakesheep.github.io/EmberProbe-MCU-Flash-Debug/)** 上位机使用 Near-DAP。EmberProbe 是一款开源免费的 VS Code 嵌入式调试扩展（[VS Code Marketplace 安装](https://marketplace.visualstudio.com/items?itemName=BakeSheep.emberprobe) · [GitHub](https://github.com/BakeSheep/EmberProbe-MCU-Flash-Debug)），**原生支持 Near-DAP 星闪无线、USB 有线与 Wi-Fi 三种连接模式，无需安装 `usbip-win2` 驱动，也无需在终端手动运行桥接脚本**，开箱提供：

- **48 路板载硬件自主推流实时采样**与多通道波形观测（超出 48 路自动由主机轮询补充）
- **变量在线改写**、外设寄存器查看与 **RTT 日志**
- **8 MHz 自动提速烧录**（失败自动回退安全时钟）与 **GDB 断点单步调试**
- **内置星闪目标板扫描/双向绑定**以及 **Wi-Fi 向导式配网与局域网发现**

### 连接步骤

1. 在 VS Code 扩展商店搜索安装 **EmberProbe**（`BakeSheep.emberprobe`），打开你的 MCU 工程工作区。
2. 在侧栏 **「MCU 配置 → 硬件后端」** 中选择 **Near-DAP**，展开 **「已连接调试器」** 并点击 Near-DAP 卡片上的 **「配置」**（也可从命令面板运行 **`EmberProbe: 配置 Near-DAP 连接（星闪 / USB 有线 / Wi-Fi）`**），按需选择连接方式：
   - **星闪无线连接**：将主机端开发板插到电脑 USB-C 口，目标端接好目标芯片 SWD（支持 Windows / Linux）。同一房间有多套板卡时，可在配置菜单中选择 **「星闪目标板配对与绑定」** 扫描附近目标板并锁定绑定（两块板同时接电脑时支持一键双向永久绑定）。
   - **USB 有线直连**：将单块开发板同时连接电脑 USB-C 与目标芯片 SWD，选择对应串口即可，无需配对（支持 Windows / Linux）。
   - **Wi-Fi 无线连接**：首次使用时将目标板临时插到电脑 USB，选择 **「通过 USB 为板卡配网」** 按步骤输入 2.4 GHz Wi-Fi 名称与密码（EmberProbe 默认保存到板卡，断电后可自动重连）；配网完成后拔掉 USB 线即可无线直连（支持 Windows / Linux / macOS）。板卡已连入 Wi-Fi 时也可直接扫描局域网发现或输入 IP 连接。
3. 点击侧栏 **「MCU 配置 → 自动检测配置」** 匹配工程中的 `*.elf` 固件与目标芯片后，即可直接点击侧栏按钮开始 **烧录固件**、**启动调试** 或打开 **实时变量监控 / 波形图**。

> 如你使用 **EmberProbe**，完成本步即可开始调试，**无需阅读下方“搭配其他调试工具”章节**。

---

## 第四步：搭配其他调试工具（Keil / OpenOCD / pyOCD / probe-rs，可选）

如果你习惯使用 **Keil MDK、OpenOCD、pyOCD、probe-rs** 等需要标准 USB `CMSIS-DAP` 或 OpenOCD TCP 接口的工具，可通过本仓库脚本将 Near-DAP 启动为本机调试探针。

### 1. 启动调试探针（三选一）

以下命令均在仓库根目录的 PowerShell 终端中执行，请将 `COMx` 替换为你电脑上实际识别到的串口号（可在设备管理器中查看）。

#### 方式一：双板星闪无线调试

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

1. **通过 USB-C 为开发板配网**：将接好目标芯片的 E528H-WS63 临时插到电脑，执行以下命令（运行后会提示输入 2.4 GHz Wi-Fi 名称和密码）：
   ```powershell
   $probe = .\tools\configure_wifi_dap.ps1 -Port COMx
   $probe
   ```
   > 任何可访问 TCP 4441 的设备均可读写、烧录和调试芯片，请仅在可信网络使用。升级后旧配置的 IP 限制也会失效。默认配置断电不保存 Wi-Fi 密码；如果希望以后上电自动连回同一个 Wi-Fi，可在命令末尾加上 `-Save`。
2. **拔掉电脑 USB 线，映射为本机虚拟探针（或直接 TCP 连接）**：看到 `State: READY` 后即可拔掉电脑与开发板之间的 USB 线（只需保持开发板供电），在 Windows 上如需兼容 Keil / pyOCD / probe-rs 可运行：
   ```powershell
   .\tools\start_virtual_dap.ps1 -WifiHost $probe.IPv4
   ```
   > 如在新终端中启动，可将 `$probe.IPv4` 替换为探针的实际 IP 地址（如 `192.168.1.50`）。Linux / macOS 用户或 OpenOCD 用户可不运行此脚本，直接通过下方 TCP 地址连接探针。
3. **常用 Wi-Fi 管理命令**：
   ```powershell
   # 查看当前 Wi-Fi 连接状态与 IP 地址
   .\tools\configure_wifi_dap.ps1 -Port COMx -Action Status

   # 在局域网内搜索已就绪（或开启了断电自动重连）的探针
   .\tools\configure_wifi_dap.ps1 -Action Discover

   # 停止 Wi-Fi 调试并清除已保存的 Wi-Fi 密码
   .\tools\configure_wifi_dap.ps1 -Port COMx -Action Stop
   ```

### 2. 在调试工具中选择探针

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

在 EmberProbe 中通过 USB 选择有线或星闪模式，或配网时选择保存到板卡。板卡断电后会恢复上次保存的模式。结束 SWD 操作后指示灯保持当前模式的颜色。切到有线或星闪会暂停 Wi-Fi 并保留已保存的网络，选择“关闭 Wi-Fi”才会清除网络。

| 灯光状态 | 含义 |
| --- | --- |
| **青色常亮** | 有线优先，空闲时也保持有线模式 |
| **蓝色常亮** | 星闪链路就绪，主机和目标板保持连接 |
| **琥珀色常亮** | Wi-Fi 已联网，调试服务已就绪 |
| **蓝色呼吸 / 双闪** | 星闪等待配对或连接握手中（极慢呼吸 = 广播等待；中速呼吸 = 扫描中；双闪 = 连接中） |
| **琥珀色呼吸** | Wi-Fi 正在联网、获取 IP 或断线重连 |
| **红色常亮** | 发生错误或告警（Wi-Fi 认证失败、SWD 通信出错或串口异常回退；SWD 恢复成功后自动清除） |
| **白色快闪** | 正在响应闪灯定位（用于快速分辨手头多块开发板；高速采样期间自动降级为白灯常亮） |

---

## 多板环境与常见操作

> EmberProbe 用户可直接在侧栏 Near-DAP 配置菜单中完成目标板扫描与双向绑定；如使用命令行或其他上位机，可执行以下 PowerShell 命令。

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

- **使用其他上位机启动虚拟 USB 调试器时提示 `usbip attach` 失败？**
  仅在搭配 Keil / pyOCD / probe-rs 等工具使用 `start_virtual_dap.ps1` 时需要 `usbip-win2`（EmberProbe 用户无需安装）；请确认已安装 `usbip-win2`，部分 Windows 环境需要以**管理员权限**打开 PowerShell 运行。
- **部分老版本第三方调试软件识别不到 `CMSIS-DAP`？**
  部分仅支持旧版 CMSIS-DAP v1（HID）的工具，可以在虚拟探针启动命令末尾加上 `-Protocol hid`：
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

- [三模式统一基准测试报告 (2026-12-20)](docs/benchmark-report.md) — USB 有线 / 星闪 SLE（近距与 5 m 隔墙）/ Wi-Fi 链路、烧录、1–48 路采样与 EmberProbe 端到端实测
- [安全说明与局域网边界](SECURITY.md) — 在公司或公共网络下使用 Wi-Fi / 调试接口前建议阅读
- [通信协议与 AT 指令规范](docs/protocol.md) — 面向二次开发者的底层协议、指令表与工作机制
- [固件架构与扩展开发指南](docs/firmware-architecture.md) — 模块边界、10 任务预算、板级外设/DMA 资源表与扩展接入清单
- [参与贡献与离线测试指南](CONTRIBUTING.md)

---

## 许可证与第三方声明

- 本项目自研代码采用 **GNU General Public License v3.0 or later**（[`LICENSE`](LICENSE)）开源，并附带 **WS63 SDK 链接例外**（[`LICENSE-EXCEPTION`](LICENSE-EXCEPTION)）。
- [`source/e528h_dap/cmsis_dap/`](source/e528h_dap/cmsis_dap/) 下的 Arm CMSIS-DAP 代码遵循 **Apache-2.0** 协议（[`LICENSE`](source/e528h_dap/cmsis_dap/LICENSE)），修改说明见 [`NOTICE`](NOTICE)。
- 二次分发编译后的 `.fwpkg` 固件前，请查阅 [`NOTICE`](NOTICE) 与上游 SDK 的许可条款。
