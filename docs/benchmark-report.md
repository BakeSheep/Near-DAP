# Near-DAP 三模式统一基准测试报告（2026-12-14）

本文归档 **E528H-WS63 Near-DAP** 在 **USB 有线**、**双板星闪 SLE** 与 **单板 Wi-Fi** 三种工作模式下的统一实板基准测试结果，覆盖链路延迟与 SWD 时钟扫频、SRAM/Flash 读写完整性、OpenOCD 固件烧录、1–48 路板载硬件自主流采样、在线改参不停流、目标复位自恢复、45 秒高负载烤机以及 EmberProbe 端到端实测。

---

## 测试环境与口径

- **测试日期**：2026-12-14（由统一基准套件 [`tools/benchmark_suite.py`](../tools/benchmark_suite.py) 生成）
- **目标 MCU**：STM32H750（`DPIDR=0x6BA02477`，`CPUID=0x411FC271`，Single Bank 128 KiB Flash）
- **目标固件镜像**：`H750_RTOS_CPP_Test.elf`（Flash 负荷 `105,764 B` / `103.29 KiB`，位于 `0x08000000..0x08019D23`，SHA-256 `7A9631D750B60984...`）
- **探针配置**：E528H-WS63（`1024 B` CMSIS-DAP 包、6 级流水、48 槽板载硬件流、Fast-R4 SWD 时序、主测试时钟 `8 MHz`）
  - **USB 有线**：单板直连目标板，USB-UART `2,000,000 bps` 二进制协议
  - **双板星闪 SLE**：主机板 USB-UART `2,000,000 bps` ↔ SLE `4M PHY / MCS=10 / MTU=1500`（常规调试 `1.50 ms`，流采样自动切换 `4.00 ms`，实测 `RSSI=-23 dBm`）
  - **单板 Wi-Fi**：2.4 GHz 802.11ax（`HE-MCS 8/9`，`RSSI=-21 dBm`）；核心链路、内存、自主流与烤机在路由器侧（`lua_nixio`）直连板卡测得，OpenOCD 与 EmberProbe 端到端经路由器 SSH 隧道转发至 PC 实测
- **采样变量配置**：单路 `uwTick`（`0x2000274C`）、连续 48 路 `g_stressFrames`（`0x200015FC..0x200016B8`）、离散 48 路（由 ELF 符号表自动解析 `48/48`）

> 注：表格中的 SWD 频率为软件请求值，物理 SWCLK 波形未另行用示波器标定；所有实测数据基于 STM32H750 目标板取得。

---

## 1. 链路交互延迟、流水线与最高稳定 SWD 时钟

| 指标 | USB 有线 | 双板星闪 SLE | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: |
| `DAP_Info` RTT w=1 (P50 / P95) | 2.021 ms / 2.465 ms | 6.105 ms / 7.548 ms | 3.148 ms / 5.451 ms |
| DPIDR RTT w=1 (P50 / 速率) | 2.058 ms / 476.39 req/s | 6.190 ms / 152.80 req/s | 3.341 ms / 274.88 req/s |
| DPIDR 6 级流水速率 (w=6) | 2,006.38 req/s | 344.22 req/s | 1,518.56 req/s |
| 满包块读吞吐 w=1 / w=6 | 107.23 / 156.02 KiB/s | 60.25 / 128.03 KiB/s | 186.76 / 256.46 KiB/s |
| 扫频最高全通过 SWD 时钟（500 kHz–12 MHz） | 12 MHz | 12 MHz | 12 MHz |
| 无线信号强度 RSSI | — | -23 dBm | -21 dBm |

---

## 2. SRAM 读写、16×16 KiB 完整性与 Flash 读回校验

| 指标 | USB 有线 | 双板星闪 SLE | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: |
| 64 KiB SRAM 写入吞吐 / 差错 | 111.71 KiB/s / 0 | 19.47 KiB/s / 0 | 173.84 KiB/s / 0 |
| 64 KiB SRAM 读取吞吐 / 差错 | 166.18 KiB/s / 0 | 87.22 KiB/s / 0 | 178.04 KiB/s / 0 |
| 16×16 KiB 连续读写差错 / 综合吞吐 | 0 错 / 129.93 KiB/s | 0 错 / 31.79 KiB/s | 0 错 / 159.55 KiB/s |
| Flash 镜像读回速度 / SHA-256 校验 | 166.64 KiB/s / PASS | 88.04 KiB/s / PASS | 175.62 KiB/s / PASS |

---

## 3. OpenOCD 固件烧录全流程与分段耗时

目标镜像 `105,764 B`（`103.29 KiB`），全流程包含 `init + reset + erase + program + verify + reset run`：

| 模式 | 档位 / 口径 | 结果 | 总耗时 (s) | 有效均速 (KiB/s) | init / erase / write / verify (s) | 备注 |
| --- | --- | :---: | ---: | ---: | --- | --- |
| USB 有线 | 1 MHz | PASS | 4.259 | 24.25 | — | |
| USB 有线 | 4 MHz | PASS | 4.292 | 24.06 | — | |
| USB 有线 | 8 MHz | PASS | 4.222 | 24.46 | 1.358 / 0.871 / 1.595 / 0.204 | |
| 双板星闪 SLE | 4 MHz (`1.5 ms`) | PASS | 7.200 | 14.34 | 1.947 / 0.913 / 4.056 / 0.381 | SLE 1.5 ms |
| 双板星闪 SLE | 8 MHz (`4.0 ms`) | PASS | 9.390 | 11.00 | 1.937 / 0.906 / 3.419 / 0.374 | SLE 4.0 ms |
| 单板 Wi-Fi | 4 MHz（经 SSH 隧道） | PASS | 4.331 | 23.85 | — | |
| 单板 Wi-Fi | 8 MHz（经 SSH 隧道） | PASS | 4.249 | 24.31 | 1.620 / 0.901 / 1.202 / 0.261 | |

---

## 4. SWD 实时采样性能（传统轮询基线 vs 1–48 路板载自主流）

所有常规矩阵项（除 `4 路连续峰值` SLE 偶发 `1` 个序列缺口外）均达到 **`batches_dropped_tx=0`、`crc_errors=0`、`swd_errors=0`、`frame_seq_gaps=0`**。

| 指标 | USB 有线 | 双板星闪 SLE | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: |
| 传统轮询基线（pipe6 单 `u32`） | 3,279.1 Hz | 514.9 Hz | 1,509.8 Hz |
| 1 路峰值（Hz / 相对轮询提速） | 28,785.3 Hz (8.78×) | 27,013.3 Hz (52.46×) | 25,369.3 Hz (16.80×) |
| 4 路连续（每路 Hz / 净吞吐） | 9,704.0 Hz / 174.08 KiB/s | 9,366.3 Hz / 168.02 KiB/s | 10,656.5 Hz / 190.70 KiB/s |
| 4 路离散（每路 Hz / 净吞吐） | 9,398.1 Hz / 168.60 KiB/s | 9,182.4 Hz / 164.72 KiB/s | 6,748.9 Hz / 120.78 KiB/s |
| 8 路连续（每路 Hz / 净吞吐） | 5,159.5 Hz / 174.87 KiB/s | 4,962.6 Hz / 168.20 KiB/s | 6,992.1 Hz / 236.37 KiB/s |
| 8 路离散（每路 Hz / 净吞吐） | 5,008.4 Hz / 169.75 KiB/s | 4,818.9 Hz / 163.33 KiB/s | 3,711.0 Hz / 125.45 KiB/s |
| 16 路连续（每路 Hz / 总点率） | 2,609.6 Hz / 41.75 kS/s | 2,581.9 Hz / 41.31 kS/s | 3,865.0 Hz / 61.84 kS/s |
| 16 路离散（每路 Hz / 总点率） | 2,527.6 Hz / 40.44 kS/s | 2,497.1 Hz / 39.95 kS/s | 1,962.7 Hz / 31.40 kS/s |
| 48 路连续（每路 Hz / 总点率） | 865.9 Hz / 41.56 kS/s | 858.0 Hz / 41.18 kS/s | 1,232.9 Hz / 59.18 kS/s |
| 48 路离散（每路 Hz / 总点率） | 864.3 Hz / 41.49 kS/s | 857.6 Hz / 41.16 kS/s | 528.5 Hz / 25.37 kS/s |
| 纯链路合成极限（synthetic） | E2E 175.24 KiB/s | 空口 257.59 KiB/s · E2E 169.47 KiB/s | E2E 882.24 KiB/s |

**瓶颈分析简述**：
- **USB 有线与双板星闪 SLE** 的多变量连续采样均接近主机端 2 Mbps USB-UART 净载荷上限（`~168–175 KiB/s`，约 `41.5 kS/s`）；SLE 4M 空口自身承载力达 `257.59 KiB/s`。
- **单板 Wi-Fi** 摆脱了 2 Mbps 串口瓶颈，纯链路合成极限达 `882.24 KiB/s`，连续多变量总采样点率提升至 **`61.84 kS/s`**（`253.64 KiB/s`）；离散多变量则受限于 WS63 单核下软件 SWD 与 Wi-Fi/lwIP 协议栈共核调度。

---

## 5. 在线改参不停流、目标复位自恢复与 45 s 高负载烤机

| 指标 | USB 有线 | 双板星闪 SLE | 单板 Wi-Fi（板卡↔路由器） |
| --- | ---: | ---: | ---: |
| 在线写参 `MEM_OP` 写 / 读 P50 | 2.737 / 2.688 ms | 9.697 / 10.647 ms | 4.606 / 4.365 ms |
| 在线写参一致率 / 期间序列缺口 | 50/50 · `gaps=0` | 50/50 · `gaps=0` | 50/50 · `gaps=3` |
| 目标复位自恢复（成功 / 均耗时） | 10/10 · 24.66 ms | 10/10 · 23.79 ms | 10/10 · 24.70 ms |
| 45 s 8 路烤机数据量 / 零丢包 | 7.431 MiB / PASS | 7.171 MiB / PASS | 8.446 MiB / PASS |

> **Wi-Fi 生命周期实测**：串口配网至 `READY` 耗时 `6.558 s`，路由器侧 UDP 局域网发现 RTT `3.098 ms`。

---

## 6. EmberProbe 端到端实测（Unlimited 采样与烧录）

通过 [`tools/emberprobe_bench_helper.cjs`](../tools/emberprobe_bench_helper.cjs) 驱动 EmberProbe 原生 `NearDapSamplingSession` 与烧录链路测得：

| 模式 | 场景 | 计划频率 (Hz) | 实测频率 (Hz) | 总点率 / 速度 | CRC 错 / 缺口 / 结果 |
| --- | --- | ---: | ---: | ---: | :---: |
| USB 有线 | `1u32` | 25,000 | 23,555.43 | 23.56 kS/s | 0 / 0 |
| USB 有线 | `4u32` 连续 / 离散 | 9,333 / 8,522 | 9,219.65 / 8,426.29 | 36.88 / 33.71 kS/s | 0 / 0 |
| USB 有线 | `8u32` 连续 / 离散 | 4,941 / 4,261 | 4,883.71 / 4,232.57 | 39.07 / 33.86 kS/s | 0 / 0 |
| USB 有线 | `16u32` 连续 / 离散 | 2,545 / 2,130 | 2,531.56 / 2,121.97 | 40.51 / 33.95 kS/s | 0 / 0 |
| USB 有线 | `48u32` 连续 / 离散 | 865 / 710 | 865.71 / 706.08 | 41.55 / 33.89 kS/s | 0 / 0 |
| USB 有线 | EmberProbe 烧录 | — | 4.297 s | 24.04 KiB/s | PASS |
| 双板星闪 SLE | `1u32` | 25,000 | 21,952.00 | 21.95 kS/s | 0 / 0 |
| 双板星闪 SLE | `4u32` 连续 / 离散 | 9,333 / 8,522 | 8,580.00 / 7,874.29 | 34.32 / 31.50 kS/s | 0 / 0 |
| 双板星闪 SLE | `8u32` 连续 / 离散 | 4,941 / 4,261 | 4,769.71 / 4,157.71 | 38.16 / 33.26 kS/s | 0 / 0 |
| 双板星闪 SLE | `16u32` 连续 / 离散 | 2,545 / 2,130 | 2,540.29 / 2,127.43 | 40.64 / 34.04 kS/s | 0 / 0 |
| 双板星闪 SLE | `48u32` 连续 / 离散 | 865 / 710 | 864.00 / 709.71 | 41.47 / 34.07 kS/s | 0 / 0 |
| 双板星闪 SLE | EmberProbe 烧录 | — | 7.549 s | 13.68 KiB/s | PASS |
| 单板 Wi-Fi | `1u32` | 25,000 | 21,411.29 | 21.41 kS/s | 0 / 0 |
| 单板 Wi-Fi | `4u32` 连续 / 离散 | 9,333 / 8,522 | 8,166.76 / 7,436.52 | 32.67 / 29.75 kS/s | 0 / 0 |
| 单板 Wi-Fi | `8u32` 连续 / 离散 | 4,941 / 4,261 | 4,410.29 / 3,810.09 | 35.28 / 30.48 kS/s | 0 / 0 |
| 单板 Wi-Fi | `16u32` 连续 / 离散 | 2,545 / 2,130 | 2,334.28 / 1,893.23 | 37.35 / 30.29 kS/s | 0 / 0 |
| 单板 Wi-Fi | `48u32` 连续 / 离散 | 865 / 710 | 842.47 / 587.43 | 40.44 / 28.20 kS/s | 0 / 0 |
| 单板 Wi-Fi | EmberProbe 烧录 | — | 4.375 s | 23.61 KiB/s | PASS |

---

## 复测命令

使用统一两步基准套件 [`tools/benchmark_suite.py`](../tools/benchmark_suite.py)（或安装后运行 `near-dap-suite`）即可复测三模式全套指标，将 `COMx`、`<router-ip>` 和 `path/to/target.elf` 替换为本地环境：

```powershell
# 第一步：双板星闪 SLE 无线全量基准（主机板接电脑，目标板接目标 MCU）
python tools/benchmark_suite.py step1-sle --port COMx --elf path/to/target.elf --out-dir build/benchmarks/latest

# 第二步：单板 USB 有线 + 路由器直连 Wi-Fi 全量基准（单板同时接电脑与目标 MCU）
python tools/benchmark_suite.py step2-single --port COMx --elf path/to/target.elf --router-host <router-ip> --out-dir build/benchmarks/latest

# 合并生成三模式汇总报告（JSON + Markdown）
python tools/benchmark_suite.py merge --step1 build/benchmarks/latest/step1-sle.json --step2 build/benchmarks/latest/step2-single.json --out-dir build/benchmarks/latest
```

> 如仅需快速冒烟或跳过可选步骤，可附加 `--quick`、`--skip wifi` 或 `--skip-emberprobe`。
