# Near-DAP 三模式统一基准测试报告（2026-12-17）

本文归档 **E528H-WS63 Near-DAP** 在 **USB 有线**、**双板星闪 SLE（近距与 5 m 隔墙）** 与 **单板 Wi-Fi** 模式下的统一实板基准测试结果，覆盖链路延迟与 SWD 时钟扫频、SRAM/Flash 读写完整性、OpenOCD 固件烧录、1–48 路板载硬件自主流采样、在线改参不停流、目标复位自恢复、45 秒高负载烤机以及 EmberProbe 端到端实测。

---

## 测试环境与口径

- **测试日期**：USB 有线与双板星闪 SLE（近距 / 5 m 隔墙）于 **2026-12-17** 在 Linux 主机实测；单板 Wi-Fi（板卡↔路由器）保留 **2026-12-14** 路由器侧实测基线（由统一基准套件 [`tools/benchmark_suite.py`](../tools/benchmark_suite.py) 生成）
- **目标 MCU**：STM32H750（`DPIDR=0x6BA02477`，`CPUID=0x411FC271`，Single Bank 128 KiB Flash）
- **目标固件镜像**：`H750_RTOS_CPP_Test.elf`
  - **2026-12-17 组（USB 有线 / 星闪 SLE 近距与 5 m 隔墙）**：Flash 负荷 `103,480 B`（`101.05 KiB`，`0x08000000..0x08019437`，SHA-256 `FC7278D85640BFBF...`）；单路 `uwTick`（`0x20002A2C`）、连续 48 路 `g_stressFrames`（`0x200015FC..0x200016B8`）、离散 48 路（ELF 符号解析 `48/48`）
  - **2026-12-14 组（单板 Wi-Fi）**：Flash 负荷 `105,764 B`（`103.29 KiB`，`0x08000000..0x08019D23`，SHA-256 `7A9631D750B60984...`）；单路 `uwTick`（`0x2000274C`）、连续 48 路 `g_stressFrames`（`0x200015FC..0x200016B8`）、离散 48 路（`48/48`）
- **探针配置**：E528H-WS63（`1024 B` CMSIS-DAP 包、6 级流水、48 槽板载硬件流、Fast-R4 SWD 时序、主测试时钟 `8 MHz`）
  - **USB 有线**：单板直连目标板，USB-UART `2,000,000 bps` 二进制协议
  - **双板星闪 SLE（近距）**：主机板 USB-UART `2,000,000 bps` ↔ SLE `4M PHY / MCS=10 / MTU=1500`（常规调试与烧录 `1.50 ms` + DAPP v1 3 级流水，流采样自动切换 `4.00 ms`）
  - **双板星闪 SLE（5 m 隔墙）**：目标端 WS63 + STM32H750 独立供电置于 5 m 隔墙外，实测 `RSSI=-79 ~ -87 dBm`（主区间 `-80 ~ -84 dBm`）；空闲 15 s 5/5 锁定 `4M / MCS=10 / 1.50 ms`
  - **单板 Wi-Fi**：2.4 GHz 802.11ax（`HE-MCS 8/9`，`RSSI=-21 dBm`）；核心链路、内存、自主流与烤机在路由器侧（`lua_nixio`）直连板卡测得，OpenOCD 与 EmberProbe 端到端经路由器 SSH 隧道转发至 PC 实测
- **判定口径**：2026-12-17 组采用严格四项分列判定（`control_ok`、`valid_result`、`delivery_ok`、`timing_ok`），烧录前执行独立只读 Flash 全量 SHA-256 读回校验（`pipeline=1` 连续 3/3 匹配）。

> 注：表格中的 SWD 频率为软件请求值，物理 SWCLK 波形未另行用示波器标定；所有实测数据基于 STM32H750 目标板取得。

---

## 1. 链路交互延迟、流水线与最高稳定 SWD 时钟

| 指标 | USB 有线 | 双板星闪 SLE（近距） | 双板星闪 SLE（5 m 隔墙） | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: | ---: |
| `DAP_Info` RTT w=1 (P50 / P95) | 2.542 / 2.669 ms | 7.297 / 8.534 ms | 8.745 / 13.079 ms | 3.148 / 5.451 ms |
| DPIDR RTT w=1 (P50 / 速率) | 2.545 ms / 392.26 req/s | 7.355 ms / 137.35 req/s | 9.075 ms / 98.89 req/s | 3.341 ms / 274.88 req/s |
| DPIDR 6 级流水速率 (w=6) | 1,746.49 req/s | 329.54 req/s | 249.35 req/s | 1,518.56 req/s |
| 满包块读吞吐 w=1 / w=6 | 102.45 / 154.18 KiB/s | 58.54 / 126.82 KiB/s | 40.05 / 87.38 KiB/s | 186.76 / 256.46 KiB/s |
| 扫频最高全通过 SWD 时钟（500 kHz–12 MHz） | 12 MHz | 12 MHz | 12 MHz | 12 MHz |
| 无线信号强度 RSSI | — | 近场（桌面） | -80 dBm（-79 ~ -87 dBm） | -21 dBm |

---

## 2. SRAM 读写、16×16 KiB 完整性与 Flash 读回校验

| 指标 | USB 有线 | 双板星闪 SLE（近距） | 双板星闪 SLE（5 m 隔墙） | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: | ---: |
| 64 KiB SRAM 写入吞吐 / 差错 | 113.01 KiB/s / 0 | 140.07 KiB/s / 0 | 135.50 KiB/s / 0 | 173.84 KiB/s / 0 |
| 64 KiB SRAM 读取吞吐 / 差错 | 166.67 KiB/s / 0 | 146.42 KiB/s / 0 | 136.48 KiB/s / 0 | 178.04 KiB/s / 0 |
| 16×16 KiB 连续读写差错 / 综合吞吐 | 0 错 / 131.93 KiB/s | 0 错 / 135.92 KiB/s | 0 错 / 126.34 KiB/s | 0 错 / 159.55 KiB/s |
| Flash 独立读回（`pipe=1` 3/3 SHA-256） | 57.3 KiB/s · 3/3 PASS | 37.5–40.4 KiB/s · 3/3 PASS | 31.5–33.3 KiB/s · 3/3 PASS | 175.62 KiB/s · PASS |
| Flash 流水读回（`pipe=6` 3/3 SHA-256） | — | — | 83.1–128.6 KiB/s · 3/3 PASS | — |

---

## 3. OpenOCD 固件烧录全流程与分段耗时

全流程包含 `init + reset + erase + program + verify + reset run`（USB 有线 / 星闪 SLE 负荷 `103,480 B`，单板 Wi-Fi 负荷 `105,764 B`）：

| 模式 | 档位 / 口径 | 结果 | 总耗时 (s) | 有效均速 (KiB/s) | init / erase / write / verify (s) | 备注 |
| --- | --- | :---: | ---: | ---: | --- | --- |
| USB 有线 | 1 MHz | PASS | 3.425 | 29.50 | — | `PacketCount [1]` |
| USB 有线 | 4 MHz | PASS | 3.419 | 29.56 | — | `PacketCount [1]` |
| USB 有线 | 8 MHz | PASS | 3.401 | 29.72 | 0.563 / 0.854 / 1.646 / 0.225 | `PacketCount [1]` |
| 双板星闪 SLE（近距） | 4 MHz (`1.5 ms`) | PASS | 4.529 | 22.32 | 1.206 / 0.915 / 1.474 / 0.428 | DAPP v1 `PacketCount [3]` |
| 双板星闪 SLE（近距） | 8 MHz (`1.5 ms`) | PASS | 4.316 | 23.41 | 1.285 / 0.923 / 1.469 / 0.432 | DAPP v1 `PacketCount [3]` |
| 双板星闪 SLE（近距） | 8 MHz (`4.0 ms`) | PASS | 7.135 | 14.16 | 1.807 / 0.955 / 3.288 / 0.608 | `PacketCount [1]` |
| 双板星闪 SLE（5 m 隔墙） | 4 MHz (`1.5 ms`，默认门控) | PASS | 5.948 | 16.99 | 1.445 / 0.922 / 3.188 / 0.494 | RSSI 门控 `PacketCount [1]` |
| 双板星闪 SLE（5 m 隔墙） | 8 MHz (`1.5 ms`，默认门控) | PASS | 6.397 | 15.80 | 1.412 / 0.910 / 3.153 / 0.462 | `-82 dBm`，门控 `win=1`，独立读回 PASS |
| 双板星闪 SLE（5 m 隔墙） | 8 MHz (`1.5 ms`，`win=2`) | PASS | 5.303 | 19.06 | 1.370 / 0.910 / 2.177 / 0.671 | `-80 dBm`，DAPP v1 `win=2`，独立读回 PASS |
| 双板星闪 SLE（5 m 隔墙） | 8 MHz (`1.5 ms`，`win=3`) | PASS | 4.971 | 20.33 | 1.406 / 0.937 / 1.711 / 0.488 | `-84 dBm`，DAPP v1 `win=3`，独立读回 PASS |
| 双板星闪 SLE（5 m 隔墙） | 8 MHz (`4.0 ms`) | PASS | 8.466 | 11.94 | 2.233 / 1.012 / 4.133 / 0.651 | `-80 dBm`，`win=1`，独立读回 PASS |
| 单板 Wi-Fi | 4 MHz（经 SSH 隧道） | PASS | 4.331 | 23.85 | — | `2026-12-14` 基线 |
| 单板 Wi-Fi | 8 MHz（经 SSH 隧道） | PASS | 4.249 | 24.31 | 1.620 / 0.901 / 1.202 / 0.261 | `2026-12-14` 基线 |

---

## 4. SWD 实时采样性能（传统轮询基线 vs 1–48 路板载自主流）

所有 2026-12-17 常规矩阵用例（USB 有线 14/14、SLE 近距 15/15、SLE 5 m 隔墙 15/15）均达到 **`control_ok=PASS`、`valid_result=PASS`**；表内每路频率为 PC 端有效采样率：

| 指标 | USB 有线 | 双板星闪 SLE（近距） | 双板星闪 SLE（5 m 隔墙） | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: | ---: |
| 传统轮询基线（pipe6 单 `u32`） | 4,936.3 Hz | 504.0 Hz | 431.9 Hz | 1,509.8 Hz |
| 1 路峰值（Hz / 相对轮询提速） | 28,550.8 Hz (5.78×) | 27,057.3 Hz (53.69×) | 19,967.7 Hz (46.24×) | 25,369.3 Hz (16.80×) |
| 4 路连续（每路 Hz / 净吞吐） | 9,734.0 Hz / 174.62 KiB/s | 9,359.1 Hz / 167.89 KiB/s | 5,783.5 Hz / 103.75 KiB/s | 10,656.5 Hz / 190.70 KiB/s |
| 4 路离散（每路 Hz / 净吞吐） | 9,402.1 Hz / 168.66 KiB/s | 9,276.3 Hz / 166.41 KiB/s | 6,107.8 Hz / 109.57 KiB/s | 6,748.9 Hz / 120.78 KiB/s |
| 8 路连续（每路 Hz / 净吞吐） | 5,161.2 Hz / 174.93 KiB/s | 4,925.3 Hz / 166.93 KiB/s | 3,915.7 Hz / 132.71 KiB/s | 6,992.1 Hz / 236.37 KiB/s |
| 8 路离散（每路 Hz / 净吞吐） | 4,960.8 Hz / 168.14 KiB/s | 4,851.5 Hz / 164.43 KiB/s | 3,214.4 Hz / 108.94 KiB/s | 3,711.0 Hz / 125.45 KiB/s |
| 16 路连续（每路 Hz / 总点率） | 2,609.2 Hz / 41.75 kS/s | 2,581.9 Hz / 41.31 kS/s | 2,091.3 Hz / 33.46 kS/s | 3,865.0 Hz / 61.84 kS/s |
| 16 路离散（每路 Hz / 总点率） | 2,520.3 Hz / 40.32 kS/s | 2,514.4 Hz / 40.23 kS/s | 1,483.3 Hz / 23.73 kS/s | 1,962.7 Hz / 31.40 kS/s |
| 48 路连续（每路 Hz / 总点率） | 866.8 Hz / 41.61 kS/s | 861.6 Hz / 41.36 kS/s | 643.2 Hz / 30.87 kS/s | 1,232.9 Hz / 59.18 kS/s |
| 48 路离散（每路 Hz / 总点率） | 865.3 Hz / 41.53 kS/s | 863.5 Hz / 41.45 kS/s | 485.2 Hz / 23.29 kS/s | 528.5 Hz / 25.37 kS/s |
| 纯链路合成极限（synthetic） | E2E 175.41 KiB/s | 空口 258.90 · E2E 169.40 KiB/s | 空口 76.50 · E2E 81.69 KiB/s | E2E 882.24 KiB/s |

**严格零丢包可持续工作点（3 × 45 s 验证）**：
- **USB 有线**：16 路连续（`2,620 Hz`）、16 路离散（`2,550 Hz`）、48 路连续/离散（`870 Hz`）及合成极限（`2,700 Hz` / `175.41 KiB/s`）均达到严格 `overrun=0`、`delivery_ok=PASS`、`timing_ok=PASS`。
- **双板星闪 SLE（近距）**：48 路连续与 48 路离散（`870 Hz` / `~166 KiB/s`）均达到严格 `zero_loss=PASS`；30 s 16 路 2 kHz 耐久流 `60,081/60,081`（`3.863 MiB`，`131.03 KiB/s`，`0` 丢帧、`0` CRC 错、`0` SWD 错 + `30/30` 在线改参）。
- **双板星闪 SLE（5 m 隔墙，`-79 ~ -84 dBm` 空口直测）**：连续 3 × 45 s 严格零丢包零超期工作点已验证至 **`8 路连续 1,100 Hz`（`37.6 KiB/s`，`overrun=0, gaps=0`）** 与 **`单路 1,000 Hz`（`6.97 KiB/s`，`overrun=0, gaps=0`）**。
- **单板 Wi-Fi**：摆脱 2 Mbps 串口瓶颈，纯链路合成极限达 `882.24 KiB/s`，连续多变量总点率达 **`61.84 kS/s`**。

---

## 5. 在线改参不停流、目标复位自恢复与 45 s 高负载烤机

| 指标 | USB 有线 | 双板星闪 SLE（近距） | 双板星闪 SLE（5 m 隔墙） | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: | ---: |
| 在线写参 `MEM_OP` 写 / 读 P50 | 2.758 / 2.706 ms | 9.982 / 12.029 ms | 18.054 / 19.871 ms | 4.606 / 4.365 ms |
| 在线写参一致率 / 期间序列缺口 | 50/50 · `gaps=1` | 50/50 · `gaps=0` | 50/50 · `gaps=0` | 50/50 · `gaps=3` |
| 目标复位自恢复（成功 / 均耗时） | 10/10 · 25.54 ms | 10/10 · 23.66 ms | 10/10 · 36.04 ms | 10/10 · 24.70 ms |
| 45 s 8 路 5 kHz 烤机数据量 / 净吞吐 | 7.431 MiB / 169.03 KiB/s | 7.224 MiB / 164.26 KiB/s | 3.744 MiB / 84.94 KiB/s | 8.446 MiB / PASS |

> **说明**：45 s 8 路 5 kHz 烤机属于满载压力项（USB 有线交付 0 错，Target 溢出 80 次；SLE 近距与 5 m 隔墙均 `control_ok=PASS`、`swd_errors=0`、`uart_tx_drops=0`）。Wi-Fi 生命周期实测：串口配网至 `READY` 耗时 `6.558 s`，路由器侧 UDP 局域网发现 RTT `3.098 ms`。

---

## 6. 5 m 隔墙自适应调速与全阶段 HIL 压力测试摘要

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
| USB 有线 | `1u32` | 25,000 | 23,575.59 | 23.58 kS/s | 0 / 0 |
| USB 有线 | `4u32` 连续 / 离散 | 9,333 / 8,522 | 9,304.16 / 8,487.42 | 37.22 / 33.95 kS/s | 0 / 0 |
| USB 有线 | `8u32` 连续 / 离散 | 4,941 / 4,261 | 4,925.23 / 4,254.89 | 39.40 / 34.04 kS/s | 0 / 0 |
| USB 有线 | `16u32` 连续 / 离散 | 2,545 / 2,130 | 2,545.22 / 2,127.42 | 40.72 / 34.04 kS/s | 0 / 0 |
| USB 有线 | `48u32` 连续 / 离散 | 865 / 710 | 865.62 / 711.33 | 41.55 / 34.14 kS/s | 0 / 0 |
| USB 有线 | EmberProbe 烧录 | — | 3.500 s | 28.87 KiB/s | PASS |
| 双板星闪 SLE（近距） | `1u32` | 25,000 | 21,839.69 | 21.84 kS/s | 1 / 1 |
| 双板星闪 SLE（近距） | `4u32` 连续 / 离散 | 9,333 / 8,522 | 8,672.27 / 7,911.66 | 34.69 / 31.65 kS/s | 0 / 0 |
| 双板星闪 SLE（近距） | `8u32` 连续 / 离散 | 4,941 / 4,261 | 4,808.65 / 4,177.18 | 38.47 / 33.42 kS/s | 1 / 0 · 0 / 0 |
| 双板星闪 SLE（近距） | `16u32` 连续 / 离散 | 2,545 / 2,130 | 2,535.40 / 2,122.53 | 40.57 / 33.96 kS/s | 1 / 1 · 0 / 0 |
| 双板星闪 SLE（近距） | `48u32` 连续 / 离散 | 865 / 710 | 864.01 / 709.70 | 41.47 / 34.07 kS/s | 0 / 0 |
| 双板星闪 SLE（近距） | EmberProbe 烧录（`win=3`） | — | 4.574 s | 22.09 KiB/s | PASS |
| 双板星闪 SLE（5 m 隔墙） | `1u32` / `8u32` 离散 / `48u32` 连续 | 25,000 / 4,261 / 865 | 12,991.46 / 3,186.27 / 341.17 | 12.99 / 25.49 / 16.38 kS/s | 有效 8/9（满载空口缺口） |
| 双板星闪 SLE（5 m 隔墙） | EmberProbe 独立烧录（默认 / `win=3`） | — | 6.495 s / 4.930 s | 15.56 / 20.50 KiB/s | PASS / PASS |
| 单板 Wi-Fi | `1u32` | 25,000 | 21,411.29 | 21.41 kS/s | 0 / 0 |
| 单板 Wi-Fi | `4u32` 连续 / 离散 | 9,333 / 8,522 | 8,166.76 / 7,436.52 | 32.67 / 29.75 kS/s | 0 / 0 |
| 单板 Wi-Fi | `8u32` 连续 / 离散 | 4,941 / 4,261 | 4,410.29 / 3,810.09 | 35.28 / 30.48 kS/s | 0 / 0 |
| 单板 Wi-Fi | `16u32` 连续 / 离散 | 2,545 / 2,130 | 2,334.28 / 1,893.23 | 37.35 / 30.29 kS/s | 0 / 0 |
| 单板 Wi-Fi | `48u32` 连续 / 离散 | 865 / 710 | 842.47 / 587.43 | 40.44 / 28.20 kS/s | 0 / 0 |
| 单板 Wi-Fi | EmberProbe 烧录 | — | 4.375 s | 23.61 KiB/s | PASS |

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
