# Near-DAP 三模式统一基准测试报告（2026-12-20）

本文归档 **E528H-WS63 Near-DAP `v0.4.0`** 在 **USB 有线**、**双板星闪 SLE（近距与 5 m 隔墙）** 与 **单板 Wi-Fi（板卡↔路由器单跳）** 模式下的统一实板基准测试结果，覆盖链路延迟与 SWD 时钟扫频、SRAM/Flash 读写完整性、OpenOCD 固件烧录、1–48 路板载硬件自主流采样、在线改参不停流、目标复位自恢复、45 秒高负载烤机以及 EmberProbe 端到端实测。

---

## 测试环境与口径

- **测试日期**：
  - **2026-12-20 组（`v0.4.0` USB 有线 / 双板星闪 SLE 近距 / 单板 Wi-Fi 路由器单跳）**：由统一基准套件 [`tools/benchmark_suite.py`](../tools/benchmark_suite.py) 在 Windows 主机（USB 有线与 SLE）与 OpenWrt 路由器侧（Wi-Fi `lua_nixio` 单跳，OpenOCD 与 EmberProbe 经 SSH 隧道校准）实测生成
  - **2026-12-17 组（双板星闪 SLE 5 m 隔墙 & 全阶段 HIL 压测基线）**：保留 `v0.3.1` Linux 主机 5 m 隔墙实测与 HIL 压力测试基线
- **目标 MCU**：STM32H750（`DPIDR=0x6BA02477`，`CPUID=0x411FC271`，Single Bank 128 KiB Flash）
- **目标固件镜像**：`H750_RTOS_CPP_Test.elf`
  - **2026-12-20 组（USB 有线 / 星闪 SLE 近距 / 单板 Wi-Fi）**：Flash 负荷 `106,000 B`（`103.52 KiB`，`0x08000000..0x08019E0F`，SHA-256 `D503C32579F44A58...`）；单路 `uwTick`（`0x2000274C`）、连续 48 路 `g_stressFrames`（`0x200015FC..0x200016B8`）、离散 48 路（ELF 符号解析 `48/48`）
  - **2026-12-17 组（星闪 SLE 5 m 隔墙）**：Flash 负荷 `103,480 B`（`101.05 KiB`，`0x08000000..0x08019437`，SHA-256 `FC7278D85640BFBF...`）；单路 `uwTick`（`0x20002A2C`）、连续 48 路 `g_stressFrames`（`0x200015FC..0x200016B8`）、离散 48 路（`48/48`）
- **探针配置**：E528H-WS63（`1024 B` CMSIS-DAP 包、6 级流水、48 槽板载硬件流、Fast-R4 SWD 时序、主测试时钟 `8 MHz`）
  - **USB 有线**：单板切换 `WIRED` 模式直连目标板，USB-UART `2,000,000 bps` 二进制协议
  - **双板星闪 SLE（近距）**：主机板 USB-UART `2,000,000 bps` ↔ SLE `4M PHY / MCS=10 / MTU=1500`（`RSSI=-27 ~ -28 dBm`，常规调试与烧录 `1.50 ms` + DAPP v1 3 级流水，流采样自动切换 `4.00 ms`）
  - **双板星闪 SLE（5 m 隔墙）**：目标端 WS63 + STM32H750 独立供电置于 5 m 隔墙外，实测 `RSSI=-79 ~ -87 dBm`（主区间 `-80 ~ -84 dBm`）；空闲 15 s 5/5 锁定 `4M / MCS=10 / 1.50 ms`
  - **单板 Wi-Fi（板卡↔路由器）**：2.4 GHz 802.11ax（`114.7 MBit/s HE-MCS 9`，`RSSI=-32 ~ -33 dBm`，路由器 `ping avg=2.53 ms`）；核心链路、内存、自主流与烤机在路由器侧（`lua_nixio`）单跳直连板卡测得，OpenOCD 与 EmberProbe 端到端经路由器 SSH 隧道转发至 PC 实测（校准隧道附加 RTT `+3.858 ms`，占比 `55.34%`）
- **判定口径**：采用严格四项分列判定（`control_ok`、`valid_result`、`delivery_ok`、`timing_ok`），烧录前均执行独立只读 Flash 全量 SHA-256 读回校验（`pipeline=1` 连续 3/3 匹配）。

> 注：表格中的 SWD 频率为软件请求值，物理 SWCLK 波形未另行用示波器标定；所有实测数据基于 STM32H750 目标板取得。

---

## 1. 链路交互延迟、流水线与最高稳定 SWD 时钟

| 指标 | USB 有线 | 双板星闪 SLE（近距） | 双板星闪 SLE（5 m 隔墙） | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: | ---: |
| `DAP_Info` RTT w=1 (P50 / P95) | 2.440 / 2.824 ms | 6.144 / 7.803 ms | 8.745 / 13.079 ms | 3.114 / 8.832 ms |
| DPIDR RTT w=1 (P50 / 速率) | 2.518 ms / 390.76 req/s | 6.157 ms / 151.51 req/s | 9.075 ms / 98.89 req/s | 3.320 ms / 258.05 req/s |
| DPIDR 6 级流水速率 (w=6) | 1,629.19 req/s | 333.92 req/s | 249.35 req/s | 1,518.75 req/s |
| 满包块读吞吐 w=1 / w=6 | 97.49 / 147.54 KiB/s | 59.56 / 127.63 KiB/s | 40.05 / 87.38 KiB/s | 173.00 / 255.04 KiB/s |
| 扫频最高全通过 SWD 时钟（500 kHz–12 MHz） | 12 MHz | 12 MHz | 12 MHz | 12 MHz |
| 无线信号强度 RSSI | — | -27 dBm（近场桌面） | -80 dBm（-79 ~ -87 dBm） | -33 dBm（均 -32 dBm） |

---

## 2. SRAM 读写、16×16 KiB 完整性与 Flash 读回校验

| 指标 | USB 有线 | 双板星闪 SLE（近距） | 双板星闪 SLE（5 m 隔墙） | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: | ---: |
| 64 KiB SRAM 写入吞吐 / 差错 | 109.84 KiB/s / 0 | 139.66 KiB/s / 0 | 135.50 KiB/s / 0 | 173.99 KiB/s / 0 |
| 64 KiB SRAM 读取吞吐 / 差错 | 163.15 KiB/s / 0 | 148.10 KiB/s / 0 | 136.48 KiB/s / 0 | 171.18 KiB/s / 0 |
| 16×16 KiB 连续读写差错 / 综合吞吐 | 0 错 / 128.27 KiB/s | 0 错 / 133.86 KiB/s | 0 错 / 126.34 KiB/s | 0 错 / 154.81 KiB/s |
| Flash 独立读回（`pipe=1` 3/3 SHA-256） | 57.1–59.8 KiB/s · 3/3 PASS | 41.1–41.4 KiB/s · 3/3 PASS | 31.5–33.3 KiB/s · 3/3 PASS | 28.3–29.9 KiB/s（SSH 隧道）· 3/3 PASS |
| Flash 流水读回（`pipe=6` SHA-256） | — | — | 83.1–128.6 KiB/s · 3/3 PASS | 174.67 KiB/s（路由器直连）· PASS |

---

## 3. OpenOCD 固件烧录全流程与分段耗时

全流程包含 `init + reset + erase + program + verify + reset run`（`2026-12-20` 三模式负荷 `106,000 B` / `103.52 KiB`，`2026-12-17` 5 m 隔墙负荷 `103,480 B` / `101.05 KiB`）：

| 模式 | 档位 / 口径 | 结果 | 总耗时 (s) | 有效均速 (KiB/s) | init / erase / write / verify (s) | 备注 |
| --- | --- | :---: | ---: | ---: | --- | --- |
| USB 有线 | 1 MHz | PASS | 3.589 | 28.85 | — | `PacketCount [1]` |
| USB 有线 | 4 MHz | PASS | 3.556 | 29.11 | — | `PacketCount [1]` |
| USB 有线 | 8 MHz | PASS | 3.575 | 28.95 | 0.484 / 0.874 / 1.761 / 0.227 | `PacketCount [1]` |
| 双板星闪 SLE（近距） | 4 MHz (`1.5 ms`) | PASS | 4.858 | 21.31 | 1.157 / 0.918 / 1.595 / 0.430 | DAPP v1 `PacketCount [3]` |
| 双板星闪 SLE（近距） | 8 MHz (`1.5 ms`) | PASS | 4.401 | 23.52 | 1.110 / 0.931 / 1.564 / 0.429 | DAPP v1 `PacketCount [3]` |
| 双板星闪 SLE（5 m 隔墙） | 4 MHz (`1.5 ms`，默认门控) | PASS | 5.948 | 16.99 | 1.445 / 0.922 / 3.188 / 0.494 | `2026-12-17` 基线，`PacketCount [1]` |
| 双板星闪 SLE（5 m 隔墙） | 8 MHz (`1.5 ms`，默认门控) | PASS | 6.397 | 15.80 | 1.412 / 0.910 / 3.153 / 0.462 | `2026-12-17` 基线，`-82 dBm`，`win=1` |
| 双板星闪 SLE（5 m 隔墙） | 8 MHz (`1.5 ms`，`win=2`) | PASS | 5.303 | 19.06 | 1.370 / 0.910 / 2.177 / 0.671 | `2026-12-17` 基线，DAPP v1 `win=2` |
| 双板星闪 SLE（5 m 隔墙） | 8 MHz (`1.5 ms`，`win=3`) | PASS | 4.971 | 20.33 | 1.406 / 0.937 / 1.711 / 0.488 | `2026-12-17` 基线，DAPP v1 `win=3` |
| 双板星闪 SLE（5 m 隔墙） | 8 MHz (`4.0 ms`) | PASS | 8.466 | 11.94 | 2.233 / 1.012 / 4.133 / 0.651 | `2026-12-17` 基线，`-80 dBm`，`win=1` |
| 单板 Wi-Fi | 4 MHz（经 SSH 隧道） | PASS | 4.691 | 22.07 | — | SSH 隧道 RTT 占比 ≈ `55.34%`（`+3.858 ms`） |
| 单板 Wi-Fi | 8 MHz（经 SSH 隧道） | PASS | 4.565 | 22.68 | 1.041 / 0.904 / 1.829 / 0.414 | SSH 隧道 RTT 占比 ≈ `55.34%`（`+3.858 ms`） |

---

## 4. SWD 实时采样性能（传统轮询基线 vs 1–48 路板载自主流）

所有常规矩阵用例（USB 有线 14/14、SLE 近距 15/15、SLE 5 m 隔墙 15/15、单板 Wi-Fi 11/11）均达到 **`control_ok=PASS`、`valid_result=PASS`**；表内每路频率为上位机端有效采样率：

| 指标 | USB 有线 | 双板星闪 SLE（近距） | 双板星闪 SLE（5 m 隔墙） | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: | ---: |
| 传统轮询基线（pipe6 单 `u32`） | 3,564.9 Hz | 503.2 Hz | 431.9 Hz | 1,474.2 Hz |
| 1 路峰值（Hz / 相对轮询提速） | 28,694.3 Hz (8.05×) | 25,160.9 Hz (50.00×) | 19,967.7 Hz (46.24×) | 25,167.7 Hz (17.07×) |
| 4 路连续（每路 Hz / 净吞吐） | 9,702.0 Hz / 174.05 KiB/s | 9,289.6 Hz / 166.65 KiB/s | 5,783.5 Hz / 103.75 KiB/s | 9,710.1 Hz / 173.76 KiB/s |
| 4 路离散（每路 Hz / 净吞吐） | 9,276.2 Hz / 166.40 KiB/s | 8,586.3 Hz / 154.03 KiB/s | 6,107.8 Hz / 109.57 KiB/s | 6,919.3 Hz / 123.82 KiB/s |
| 8 路连续（每路 Hz / 净吞吐） | 5,152.0 Hz / 174.62 KiB/s | 4,990.6 Hz / 169.14 KiB/s | 3,915.7 Hz / 132.71 KiB/s | 6,906.3 Hz / 233.46 KiB/s |
| 8 路离散（每路 Hz / 净吞吐） | 5,012.5 Hz / 169.89 KiB/s | 4,601.8 Hz / 155.97 KiB/s | 3,214.4 Hz / 108.94 KiB/s | 3,822.3 Hz / 129.21 KiB/s |
| 16 路连续（每路 Hz / 总点率） | 2,608.7 Hz / 41.74 kS/s | 2,582.6 Hz / 41.32 kS/s | 2,091.3 Hz / 33.46 kS/s | 3,475.6 Hz / 55.61 kS/s |
| 16 路离散（每路 Hz / 总点率） | 2,530.0 Hz / 40.48 kS/s | 2,475.4 Hz / 39.61 kS/s | 1,483.3 Hz / 23.73 kS/s | 1,998.7 Hz / 31.98 kS/s |
| 48 路连续（每路 Hz / 总点率） | 866.8 Hz / 41.61 kS/s | 865.1 Hz / 41.52 kS/s | 643.2 Hz / 30.87 kS/s | 1,276.6 Hz / 61.27 kS/s |
| 48 路离散（每路 Hz / 总点率） | 865.9 Hz / 41.56 kS/s | 856.8 Hz / 41.13 kS/s | 485.2 Hz / 23.29 kS/s | 690.4 Hz / 33.14 kS/s |
| 纯链路合成极限（synthetic） | E2E 175.06 KiB/s | 空口 262.19 · E2E 169.02 KiB/s | 空口 76.50 · E2E 81.69 KiB/s | E2E 767.22 KiB/s |

**严格零丢包可持续工作点**：
- **USB 有线**：`48u32_cont`（`870 Hz` / `167.13 KiB/s`）、`48u32_scat`（`870 Hz` / `166.95 KiB/s`）及 `synthetic`（`2,700 Hz` / `175.06 KiB/s`）均达到严格 `overrun=0`、`delivery_ok=PASS`、`timing_ok=PASS`、`zero_loss=PASS`；`16u32_cont` 与 `16u32_scat` 均 `overrun=0`、`delivery_ok=PASS`。
- **双板星闪 SLE（近距）**：全部 15/15 用例 `delivery_ok=PASS`，`48u32_cont`（`870 Hz` / `166.79 KiB/s`）与空口合成极限（`4,000 Hz` / `262.19 KiB/s`）达到严格 `overrun=0`、`zero_loss=PASS`。
- **双板星闪 SLE（5 m 隔墙，`-79 ~ -84 dBm`，`2026-12-17` 3×45 s 验证）**：严格零丢包零超期工作点验证至 **`8 路连续 1,100 Hz`（`37.6 KiB/s`，`overrun=0, gaps=0`）** 与 **`单路 1,000 Hz`（`6.97 KiB/s`，`overrun=0, gaps=0`）**。
- **单板 Wi-Fi（板卡↔路由器）**：摆脱 2 Mbps 串口瓶颈，纯链路合成极限达 `767.22 KiB/s`（同拓扑 PC 跨网段直连亦达 `799.09 KiB/s`），48 路连续总点率达 **`61.27 kS/s`**（`246.83 KiB/s`），48 路离散达 `690.4 Hz`。

---

## 5. 在线改参不停流、目标复位自恢复与 45 s 高负载烤机

| 指标 | USB 有线 | 双板星闪 SLE（近距） | 双板星闪 SLE（5 m 隔墙） | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: | ---: |
| 在线写参 `MEM_OP` 写 / 读 P50 | 2.932 / 2.957 ms | 8.393 / 7.957 ms | 18.054 / 19.871 ms | 4.332 / 4.528 ms |
| 在线写参一致率 / 期间序列缺口 | 50/50 · `gaps=0` | 50/50 · `gaps=0` | 50/50 · `gaps=0` | 50/50 · `gaps=3` |
| 目标复位自恢复（成功 / 均耗时） | 10/10 · 23.41 ms | 10/10 · 22.66 ms | 10/10 · 36.04 ms | 10/10 · 24.30 ms |
| 45 s 高负载烤机数据量 / 净吞吐 | 7.425 MiB / 168.92 KiB/s | 7.181 MiB / 163.35 KiB/s | 3.744 MiB / 84.94 KiB/s | 8.352 MiB / 189.97 KiB/s |

> **说明**：45 s 烤机属于满载压力项（USB 有线与 SLE 为 8 路 5 kHz，Wi-Fi 为 8 路 6.5 kHz；三模式均 `control_ok=PASS`、`valid_result=PASS`、`swd_errors=0`）。Wi-Fi 生命周期实测：启用 NV 已保存配置恢复至 `READY` 耗时 `6.17 s`，路由器侧 `ping avg=2.53 ms`，UDP 局域网发现 RTT `14.171 ms`。

---

## 6. 5 m 隔墙自适应调速与全阶段 HIL 压力测试摘要（2026-12-17 基线）

- **SLE 自适应调速（5 m 隔墙 10 s × 16 路 4 kHz 空口过载，`-79 ~ -83 dBm`）**：
  - 固定档位实测：`4M / MCS6 / 导频 4:1` 吞吐最高（**`69.52 KiB/s`**），高于 `4M / MCS10 / 16:1`（`59.75 KiB/s`）；退回 `2M / MCS6` 跌至 `19.29 KiB/s`，`2M / MCS4` 跌至 `10.44 KiB/s`。
  - 默认自适应策略从 `4M / MCS10` 平滑切入 `4M / MCS6`（实测 `61.68 KiB/s`），全程保持 `4M PHY` 不误降 `2M`，停流后自动恢复 `4M / MCS10`。
- **全阶段 HIL 压测（[`tests/firmware/hil/stress_hil.py`](../tests/firmware/hil/stress_hil.py)）**：
  - **近距 SLE & USB 有线**：8/8（SLE `4.18–4.33 s`）与 6/6（有线 `3.27–3.37 s`）连续烧录全通；`gdb-multiarch` + OpenOCD FreeRTOS 14 线程、20/20 硬件断点、50× `stepi`、在线写内存、20× halt/resume 全通；30 s 16 路 2 kHz 耐久流 `0` 丢帧 + `30/30` 在线改参；4 kHz/5 kHz 流中 50/50（SLE）与 100/100（有线）在线写入 + 10/10 MPU 故障恢复全通；USB/IP v2/v1 与 OpenOCD TCP 桥接全通。
  - **5 m 隔墙 SLE**：`openocd` + `gdb` + `verify` **5/5 全通**（含 8/8 连续烧录、128 KiB dump 逐字节匹配、FreeRTOS 14 线程 + 20/20 硬件断点调试）；`dap` **9/9 全通**（含 6 级流水 `451.9 rps / 163.05 KiB/s` 与 2,000× 零空闲 AP 写）；`stream` 21/21 全程零控制超时、零断链、零 SWD 错（25/25 急速启停与保活自动停流 PASS，30 s 耐久流 `102.29 KiB/s` + `30/30` 在线改参）。

---

## 7. EmberProbe 端到端实测（Unlimited 采样与烧录）

通过 [`tools/emberprobe_bench_helper.cjs`](../tools/emberprobe_bench_helper.cjs) 驱动 EmberProbe 原生 `NearDapSamplingSession` 与烧录链路测得：

| 模式 | 场景 | 计划频率 (Hz) | 实测频率 (Hz) | 总点率 / 速度 | CRC 错 / 缺口 / 结果 |
| --- | --- | ---: | ---: | ---: | :---: |
| USB 有线 | `1u32` | 25,000 | 23,744.59 | 23.74 kS/s | 0 / 0 |
| USB 有线 | `4u32` 连续 / 离散 | 9,147 / 9,147 | 9,089.29 / 9,070.36 | 36.36 / 36.28 kS/s | 0 / 0 · 1 / 1 |
| USB 有线 | `8u32` 连续 / 离散 | 4,941 / 4,941 | 4,925.11 / 4,925.07 | 39.40 / 39.40 kS/s | 0 / 0 |
| USB 有线 | `16u32` 连续 / 离散 | 2,545 / 2,545 | 2,545.17 / 2,535.46 | 40.72 / 40.57 kS/s | 0 / 0 |
| USB 有线 | `48u32` 连续 / 离散 | 865 / 865 | 865.75 / 862.29 | 41.56 / 41.39 kS/s | 0 / 0 |
| USB 有线 | EmberProbe 烧录 | — | 3.490 s | 29.66 KiB/s | PASS |
| 双板星闪 SLE（近距） | `1u32` | 25,000 | 20,552.38 | 20.55 kS/s | 0 / 0 |
| 双板星闪 SLE（近距） | `4u32` 连续 / 离散 | 9,147 / 9,147 | 8,429.83 / 7,917.90 | 33.72 / 31.67 kS/s | 0 / 0 |
| 双板星闪 SLE（近距） | `8u32` 连续 / 离散 | 4,941 / 4,941 | 4,770.00 / 4,497.56 | 38.16 / 35.98 kS/s | 0 / 0 |
| 双板星闪 SLE（近距） | `16u32` 连续 / 离散 | 2,545 / 2,545 | 2,530.61 / 2,491.62 | 40.49 / 39.87 kS/s | 0 / 0 |
| 双板星闪 SLE（近距） | `48u32` 连续 / 离散 | 865 / 865 | 864.01 / 860.56 | 41.47 / 41.31 kS/s | 0 / 0 |
| 双板星闪 SLE（近距） | EmberProbe 烧录（`win=3`） | — | 4.415 s | 23.45 KiB/s | PASS |
| 双板星闪 SLE（5 m 隔墙） | `1u32` / `8u32` 离散 / `48u32` 连续 | 25,000 / 4,261 / 865 | 12,991.46 / 3,186.27 / 341.17 | 12.99 / 25.49 / 16.38 kS/s | `2026-12-17` 基线（有效 8/9） |
| 双板星闪 SLE（5 m 隔墙） | EmberProbe 独立烧录（默认 / `win=3`） | — | 6.495 s / 4.930 s | 15.56 / 20.50 KiB/s | PASS / PASS |
| 单板 Wi-Fi（SSH 隧道） | `1u32` | 25,000 | 21,109.12 | 21.11 kS/s | 0 / 0 |
| 单板 Wi-Fi（SSH 隧道） | `4u32` 连续 / 离散 | 9,147 / 9,147 | 7,844.25 / 7,771.58 | 31.38 / 31.09 kS/s | 0 / 0 |
| 单板 Wi-Fi（SSH 隧道） | `8u32` 连续 / 离散 | 5,136 / 5,136 | 4,537.34 / 4,406.61 | 36.30 / 35.25 kS/s | 0 / 0 |
| 单板 Wi-Fi（SSH 隧道） | `16u32` 连续 / 离散 | 2,737 / 2,737 | 2,486.65 / 2,401.93 | 39.79 / 38.43 kS/s | 0 / 0 |
| 单板 Wi-Fi（SSH 隧道） | `48u32` 连续 / 离散 | 954 / 954 | 925.64 / 837.96 | 44.43 / 40.22 kS/s | 0 / 0 |
| 单板 Wi-Fi（SSH 隧道） | EmberProbe 烧录 | — | 4.748 s | 21.80 KiB/s | PASS |

---

## 8. 复测命令

使用统一两步基准套件 [`tools/benchmark_suite.py`](../tools/benchmark_suite.py)（或安装后运行 `near-dap-suite`）即可复测全套指标；将 `<serial-port>`（如 `COMx` 或 `/dev/ttyUSB0`）、`<router-ip>` 和 `path/to/target.elf` 替换为本地环境，按需通过 `--openocd`（或环境变量 `OPENOCD_BIN`）与 `--emberprobe-dir`（或环境变量 `EMBERPROBE_DIR`）指定外部工具目录：

```bash
# 第一步：双板星闪 SLE 无线全量基准（主机板接电脑，目标板接目标 MCU）
python tools/benchmark_suite.py step1-sle --port <serial-port> --elf path/to/target.elf --out-dir build/benchmarks/latest

# 第二步：单板 USB 有线 + 路由器直连 Wi-Fi 全量基准（单板同时接电脑与目标 MCU）
python tools/benchmark_suite.py step2-single --port <serial-port> --elf path/to/target.elf --router-host <router-ip> --out-dir build/benchmarks/latest

# 合并生成三模式汇总报告（JSON + Markdown）
python tools/benchmark_suite.py merge --step1 build/benchmarks/latest/step1-sle.json --step2 build/benchmarks/latest/step2-single.json --out-dir build/benchmarks/latest
```

> 如仅做无写入只读 Flash 读回取证，可附加 `--only flash_readback`；如仅需快速冒烟或跳过可选步骤，可附加 `--quick`、`--skip wifi` 或 `--skip-emberprobe`。
