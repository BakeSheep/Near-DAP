<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# WS63 双调试器降功率对照

用固定的两块调试器、相同方位、相同配对关系，改变建链前的发射功率档位。在 Host 读到的是 Target 发射方向的 RSSI，反方向要在 Target 读取。两端各降 12 dB，单向链路预算各减少约 12 dB。测试不能复现墙体、多径或干扰，不能把档位换算成具体距离。

## 构建与范围

仅在构建实验固件时向构建进程设置环境变量 `E528H_RF_LAB=1`，再按 [项目说明](../README.md) 运行构建。用独立的构建目录并重新执行 CMake 配置。升级两张调试器选择 `ws63-liteos-app_load_only.fwpkg`，只写从 `0x230000` 开始的 WS63 应用。常规构建移除该变量，在新的构建目录确认符号表不含 `e528h_rf_lab_power`。

本次使用 WS63 SDK `e5358b13`。该版本的 `sle_customize_max_pwr` 返回不支持。实验代码通过控制器符号读写 RAM 中的默认发射档位。更换 SDK 时需要重新确认这些私有符号、档位表和对端响应。测试不写功率 NV、校准数据或 eFuse，不改变 PHY、MCS 或间隔策略。

- `AT+E5PWR?` 回读当前档位、标称 dBm、NV 最高档位和启动参考档位。首次设置前读取当前值作为参考。当前两张板的默认回复是 `3,6,3,3`。
- `AT+E5PWR=-6` 选择最低档。还可选择 `-2`、`2`、`6`。任何档位都不能超过启动参考值和 NV 上限。扫描、连接中、已连接、SWD 占用或流运行期间拒绝设置。空闲时可发 `AT+E5PWR=DEFAULT` 恢复。复位也会恢复。
- 实验版 BIN `0x11` 只接受空载荷查询，返回四个字节，第二个按有符号数解释。普通固件无这两个测试入口。标称功率来自档位表，实际效果用对端 RSSI 验证。

## Linux 复测

安装 pyserial。仅使用空闲调试器。脚本会打开两路串口，使用临时 Host 角色，并在功率测试结束后通过 DTR 和 RTS 复位两板。Host 应事先固定配对到该 Target，Target 接受该 Host 或为 ANY。串口路径、MAC 和输出文件按现场填写，结果文件不覆盖。

```bash
python3 tools/benchmark_sle_power.py \
  --host "$HOST_PORT" --host-mac "$HOST_MAC" --host-power=-6 \
  --target "$TARGET_PORT" --target-mac "$TARGET_MAC" --target-power=-6 \
  --baud 2000000 --seconds 3 --air-seconds 45 --sustained 1000 \
  --trace-uart --out build/rf-lab/results/low-repeat.json
```

先将两端功率设为 `DEFAULT`，再分别降低一端、降低双端并恢复。保持测试参数不变，每组使用新的输出文件。旧固件基线可同时省略两个功率参数。每次先检查 MAC、配对和 SWD 所有权。功率测试还会核对设置前、设置后、停流后和复位后的档位。

所有流均为 16 路板内合成数据，固件跳过 SWD 端口申请。400 Hz 经过 PC 串口校验，4,000 Hz 只到 Host，`--sustained` 可追加指定频率的 Host 接收测试。长达 10 秒及以上的 Host 接收测试在流中每约 5 秒查询双向 RSSI，记录本地状态快照。开启 `--trace-uart` 时额外保存 Host 串口输入到同名 `.uart` 文件。记录中可能含设备地址，分享前检查。

判定须同时查看会话错误、`control_ok`、`delivery_ok` 和 `timing_ok`。空口帧序完整时仍可能有 Target 采样溢出，PC 收到的帧也可能 CRC 失败。失败会话保留已完成的用例，后续重试另建文件。详见 [统一基准测试报告](benchmark-report.md)。
