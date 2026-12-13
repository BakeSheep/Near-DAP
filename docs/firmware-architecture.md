# Near-DAP WS63 固件架构与扩展开发指南

本文档描述 E528H-WS63 统一固件（`source/e528h_dap/`）的模块边界、RTOS 任务预算、板级外设与 DMA 资源表、锁顺序与中断不变量，以及在不影响 SWD 调试与高频自主采样的前提下接入新可选服务的标准流程。

---

## 1. 模块分层与职责边界

```text
source/e528h_dap/
├── e528h_dap.c                 # 应用入口 (app_run)、SWD 仲裁适配与对外兼容门面
├── e528h_dap_transport.h       # 跨模块公开契约、功能位掩码与状态结构
├── e528h_dap_gpio.c            # SWD / nRESET / UART1 高阻保护与 Fast-R4 硬件引脚控制
├── e528h_dap_led.c             # WS2812 RGB 状态灯状态机（只读仲裁快照，不碰 SWD）
├── e528h_dap_bin.c             # UART0 高速二进制会话、命令分发、回复缓存与自恢复
├── e528h_dap_sle.c             # 星闪 SLE 主/从角色、扫描、配对绑定、流控与空气帧桥接
├── e528h_dap_wifi.c            # 2.4 GHz Wi-Fi STA、TCP 4441 服务端、UDP 发现与低延迟 Hook
├── e528h_dap_stream.c          # 自主采样会话控制、启停排水与多传输路由
├── core/
│   ├── session.h               # 统一会话身份 (sink, generation) 与显式传输优先级
│   └── arbiter.h/.c            # 纯 C SWD 端口仲裁器（优先级抢占、两段式接管、状态快照）
├── board/
│   └── resources.h/.c          # 静态引脚/外设冲突编译期断言 + 运行时外设/DMA 租约表
├── protocol/
│   ├── dap_validate.h/.c       # CMSIS-DAP 请求边界校验与原子批处理长度守卫
│   ├── bin_frame.h/.c          # 0xA55A 二进制帧解析、CRC-16/CCITT-FALSE 与重同步
│   └── dap_at.h / at.c         # UART AT 命令表、参数解析与异步 AT DAP 任务
├── stream/
│   ├── stream_types.h          # 采样配置、批包头、内联 MEM_OP 与统计结构
│   ├── read_plan.h/.c          # SRAM 对齐合并 / 外设保序保宽读计划编译器
│   ├── tx.h/.c                 # 16 槽 SPSC 送信环、Wi-Fi 聚包、保活、停流通知与 64B 统计编码
│   └── sampler.h/.c            # TIMER_2 硬件定时 ISR (ITCM) 与 SWD 自主采样热路径 (SRAM)
├── services/
│   ├── service.h               # 可选扩展服务统一操作契约 (e528h_service_ops_t)
│   └── identify.h/.c           # 闪灯定位无 SWD 业务（AT+E5ID 与 BIN_CMD_IDENTIFY 共用）
├── transport/
│   ├── link_policy.h/.c        # Wi-Fi 加密白名单 (WPA2/WPA3) 与 SLE 删配对安全策略
│   ├── uart0_state.h/.c        # UART0 RX 单写指针、TX 环形队列与 DMA 超时 cookie 状态机
│   ├── uart0.h/.c              # UART0 硬件驱动、单次受控 DMA 发送与 115200 AT 恢复
│   ├── sle_state.h/.c          # SLE 暂停掩码、信用计数、握手看门狗、MTU 校验与 RSSI 缓存
│   └── wifi_session.h/.c       # Wi-Fi 会话代数、select 轮询规划、发送截止预算与 NV 清除状态
└── cmsis_dap/
    ├── DAP.h / DAP.c           # Arm CMSIS-DAP v2.1.2 命令解释器（含异步中止与时钟下限）
    └── SW_DP.c                 # Fast-R4 紧循环 SWD 位序收发（关键路径常驻 ITCM）
```

**分层依赖原则**：
- `core/`、`board/`、`protocol/`、`transport/*_state.c`、`stream/read_plan.c`、`stream/tx.c`、`services/identify.c` 均为可独立在宿主机 C11 编译测试的纯 C 状态机模块，不直接依赖 WS63 SDK 硬件寄存器。
- 宿主机离线单元测试位于 `tests/firmware/`，通过 CMake + Ninja + CTest 运行，不依赖实板或 SDK。

---

## 2. RTOS 任务清单（固定 12 个任务，共 70 KiB 栈）

WS63 可用 SRAM 与任务调度预算紧张，**默认生产构建禁止为未启用的扩展功能新增常驻 RTOS 任务**。当前 12 个生产任务清单如下：

| 任务名 | 所在模块 | 优先级（值越小越高） | 栈大小 | 职责 |
| --- | --- | ---: | ---: | --- |
| `E528hSamp` | `e528h_dap_stream.c` / `stream/sampler.c` | `10` | `0x1000` (4 KiB) | 硬件定时器自主 SWD 采样与批包组装 |
| `E528hStrmTx` | `e528h_dap_stream.c` | `11` | `0x1400` (5 KiB) | 16 槽采样批包消费与多传输发送 |
| `E528hUartTx` | `transport/uart0.c` | `11` | `0x1000` (4 KiB) | UART0 高速异步帧发送（受控单次 DMA + 轮询回退） |
| `E528hDapWifi` | `e528h_dap_wifi.c` | `14` | `0x2000` (8 KiB) | Wi-Fi STA 状态机、`lwip_select` 接入与 UDP 发现 |
| `E528hWifiCmd` | `e528h_dap_wifi.c` | `14` | `0x1400` (5 KiB) | Wi-Fi TCP 命令队列执行与响应聚包发送 |
| `E528hDapTgt` | `e528h_dap_sle.c` | `14` | `0x2800` (10 KiB) | SLE TARGET 请求处理、连接/扫描/看门狗循环 |
| `E528hDapBin` | `e528h_dap_bin.c` | `15` | `0x2000` (8 KiB) | UART0 RX DMA/FIFO 收帧解析与控制/路由分发 |
| `E528hDapBinTx` | `e528h_dap_bin.c` | `15` | `0x2000` (8 KiB) | SLE HOST 异步回包与无线流批包转发至 UART0 |
| `E528hWired` | `e528h_dap_bin.c` | `16` | `0x1000` (4 KiB) | 有线二进制 `DAP_WIRED` 串行执行工人 |
| `E528hDapAt` | `protocol/at.c` | `19` | `0x1000` (4 KiB) | 传统 AT 异步 `DAP_Transfer` / `TransferBlock` 执行 |
| `E528hDapLed` | `e528h_dap_led.c` | `24` | `0x0800` (2 KiB) | WS2812 RGB 呼吸灯与闪灯定位渲染 |
| `E528hDapInit` | `e528h_dap_sle.c` | `26` | `0x2000` (8 KiB) | 启动阶段 SLE 协议栈初始化、NV 恢复与建链 |
| **合计** | **12 个任务** | — | **`0x11800` (70 KiB)** | — |

---

## 3. 板级硬件与 DMA 资源表（`board/resources.h`）

E528H-WS63 的固定硬件分配通过 `_Static_assert` 在编译期强制防冲突，可选扩展通过 `e528h_res_manager_t` 在运行时原子申请与回滚。

| 资源 | 归属 | 状态 | 说明 |
| --- | --- | --- | --- |
| `UART0` | 系统固定 | 占用 | 上位机 AT / 二进制帧主链路；禁止直接混入未封装的扩展原始字节 |
| `UART1` (`GPIO_16` RX1 / `GPIO_15` TX1) | 系统固定 | 保留用于 SWD | `GPIO_16` = `SWDIO`，`GPIO_15` 强制高阻输入；根 `CMakeLists.txt` 使用 `--wrap=uapi_uart_init` 等拦截 SDK 误初始化 |
| `GPIO_12` / `GPIO_13` | 系统固定 | SWD 端口 | `GPIO_12` = `SWCLK`，`GPIO_13` = 可选开漏 `nRESET`（断连高阻无上下拉） |
| `GPIO_05` | 系统固定 | 状态灯 | WS2812 RGB 单线 LED；采样期间稳态零关中断刷屏 |
| `TIMER_1` | 系统固定 | 软定时池 | UART0 RX 轮询与 SLE 流控信用等待软定时器 |
| `TIMER_2` | 系统固定 | 硬件采样定时器 | 自主高频流专用硬件周期定时器（动态读取 TCXO 频率） |
| `UART2` (`GPIO_07` / `GPIO_08`) | 候选扩展 | 默认未初始化 | 仅在未来真实串口透传扩展开启且通过 `e528h_res_acquire` 申请 `E528H_RES_UART2_CAND` 时才可占用 |
| `B_DMA`（共 4 通道） | 共享预算 | 受限资源 | WS63 `B_DMA_CHANNEL_MAX_NUM = 4`；UART0 RX/TX 在高速模式动态使用，扩展服务必须显式声明通道需求并在失败时全量回滚 |

### 关键内存热区预算（ITCM / SRAM）

- WS63 ITCM 总容量为 16 KiB（`0x4000`）。主程序仅将以下最热路径放入 `.patch.text.on.itcm`：
  - `SW_DP.c.obj`（Fast-R4 SWD 紧循环，`1260 B`）
  - `e528h_dap_wifi.c.obj`（`wifi_dap_tx_low_latency_hook`，`124 B`）
  - `sampler.c.obj`（`TIMER_2` 采样中断 ISR，`72 B`）
  - `bin_frame.c.obj`（CRC-16/CCITT-FALSE 热函数，`36 B`）
- 任何新增代码**不得**向 `.patch.text.on.itcm` 添加非热路径函数；修改热区结构体时应确保 `ws63-liteos-app.map` 的 `tcm_text_free_bytes >= 1880 B`。

---

## 4. 锁顺序、临界区与并发不变量

为杜绝死锁与中断优先级反转，所有模块必须严格遵守以下锁层级（由外向内获取，严禁反向加锁）：

```text
1. transport_session_lock  (如 g_bin_tx_mutex / SLE 连接管理锁 / Wi-Fi g_wifi_mutex)
2. stream_ctrl_mutex       (g_stream_ctrl_mutex，序列化 STREAM_START / STOP / STATS / MEM_OP)
3. arbiter_mutex           (g_dap_mutex，保护 SWD 端口归属与两段式接管)
4. tx_mutex                (如 g_wifi_tx_mutex / SLE 发送锁，仅保护单连接发送序列化)
5. irq_lock                (osal_irq_lock / osal_irq_restore，极短内存/标志原子段)
```

**强制不变量**：
1. **禁止在 `osal_irq_lock()` 内调用任何阻塞/唤醒原语**（`osal_sem_up`、`osal_sem_down`、`osal_mutex_lock`、`osal_msleep`、网络/UART I/O 或传输状态回调）。例如停流必须先在 `irq_lock` 内关硬件定时器并清运行标志，退出 `irq_lock` 后再调用 `osal_sem_up` 与传输层通知（`e528h_stream_stop_and_notify`）。
2. **禁止在持有全局锁时跨模块同步停流**：`e528h_dap_execute` 在仲裁器返回 `E528H_ARB_NEED_STOP_STREAM` 时必须先释放 `g_dap_mutex`，调用 `e528h_dap_stream_force_stop()` 完成后再重新加锁并凭 `takeover_token` 提交接管（`e528h_arbiter_commit`）。
3. **禁止在 `g_wifi_tx_mutex` 内先锁再关连接**：Wi-Fi 断连清理必须先标记 `closing = true` 并调用 `lwip_shutdown(fd, SHUT_RDWR)` 唤醒正在阻塞的发送者，然后再获取 `g_wifi_tx_mutex` 分离 `fd` 并等待命令队列排水哨兵（`g_wifi_end_req`）。
4. **64 位跨线程时间戳在 RV32 上必须受保护**：`last_rx_us`、统计累加器等 64 位字段在读写两端均通过 `osal_irq_lock()` 或互斥锁保护，防止 32 位 RISC-V 撕裂读。
5. **UART0 RX/TX DMA 生命周期**：RX DMA 模式下 `rx_head` 仅由 `bin_worker_task` 单一写入，`rx_pending()` 严格只读；TX DMA 超时必须先 `uapi_dma_end_transfer()` 并校对传输 `cookie`，迟到中断回调直接丢弃。
6. **回调函数零阻塞**：SLE/Wi-Fi SDK 回调及定时器 ISR 仅更新状态机并投递队列/信号量，绝不执行睡眠或慢速同步操作。

### SWD 仲裁与两段式接管状态机（`core/arbiter.c`）

传输优先级严格固定为 `UART (3) > SLE (2) > WIFI (1) > NONE (0)`，并按 `(sink, generation)` 识别会话归属。当高优先级会话请求抢占正在运行的低优先级自主采样流时，采用**无锁跨模块停流 + Token 提交**的两段式交接，避免 `g_dap_mutex` 与 `g_stream_ctrl_mutex` 互锁：

```mermaid
stateDiagram-v2
    [*] --> Idle: owner = NONE
    Idle --> DapOwned: request(DAP) / GRANTED
    Idle --> StreamOwned: request(STREAM) / GRANTED
    DapOwned --> DapOwned: 更高优先级 request(DAP) / 直接抢占并记录旧会话 preempted
    DapOwned --> StreamOwned: 同会话或更高优先级 request(STREAM) / GRANTED
    DapOwned --> Idle: DAP_Disconnect 或 release_session
    StreamOwned --> TakeoverPending: 更高优先级 request(DAP) / NEED_STOP_STREAM + token
    TakeoverPending --> DapOwned: 解锁 -> force_stop(victim) -> commit(token) / GRANTED
    TakeoverPending --> StreamOwned: 请求方断连或被更高优先级覆盖 / cancel(token) 或 SUPERSEDED
    StreamOwned --> DapOwned: 正常 STREAM_STOP 且 KEEP_CONNECTED
    StreamOwned --> Idle: STREAM_STOP（未保留连接）或中止释放
```

### 无线安全策略与信任边界（`transport/link_policy.c`）

- **Wi-Fi 加密白名单（`CRIT-02`）**：STA 关联强制开启 `strengthen_verify = 1`；关联成功后、启动 DHCP 之前校验 `wifi_sta_get_last_conn_security_type()`，仅放行 `WPA2PSK`、`SAE`、`WPA3_WPA2_PSK_MIX`，遇到同名 `OPEN`/`WEP`/`WPA1` 降级 AP 立即断开并上报 `AUTH_FAIL`。
- **Wi-Fi 凭据清理（`FW-M12`–`FW-M14`）**：`AT+E5WIFI` 与非持久化配置一律向 NV Key `0x5281` 写入全零记录，且仅在写入成功时清除 `g_config_saved`；工作线程栈上的 `pre_shared_key` 在调用 `wifi_sta_connect()` 后立即通过 `memset_s` 清零（SDK 内部残留副本边界详见 [SECURITY.md](../SECURITY.md)）。
- **SLE 配对保护（`CRIT-03`）**：MTU/属性发现超时或瞬态干扰仅触发断连与退避，不再自动清除 NV 配对记录；已被用户 `PEER` 固定对端时亦不因一般配对/鉴权异常误删绑定，仅在显式密钥不匹配（非固定对端）或用户主动执行 `AT+E5ROLE=UNPAIR` 时清除配对。

---

## 5. 新增可选扩展服务接入清单

当未来需要接入新的可选外设服务（如第二路串口透传、辅助定时器/PWM 等）时，按以下清单实施：

1. **定义服务实现**：在 `source/e528h_dap/services/` 下实现 `e528h_service_ops_t`（`services/service.h`）：
   - `capabilities()`：明确声明 `E528H_SVC_CAP_NON_SWD`、`E528H_SVC_CAP_BOUNDED_QUEUE`、`E528H_SVC_CAP_TX_CREDITS`、`E528H_SVC_CAP_USES_DMA` 等能力位。
   - `open(session, cfg, cfg_len)`：通过 `board/resources.h` 的 `e528h_res_acquire()` 申请所需外设与 DMA 通道；任意子步骤失败必须立即调用 `e528h_res_release()` 全量回滚，绝不泄漏外设或 DMA。
   - `submit(session, data, len)`：校验会话身份 `(sink, generation)`；队列满或无发送信用时立即返回 `E528H_SVC_ERR_BUSY`，绝不阻塞主通道或抢占 SWD 仲裁器。
   - `cancel(session)` / `close(session)` / `on_disconnect(session)`：仅响应当前持有会话，保证重复关闭幂等，释放所有队列与板级租约，并在硬件回调中核对 `generation` 丢弃旧会话迟到事件。
2. **禁止耦合 SWD**：非 SWD 服务的 `open`/`submit`/`close` 不得获取 `g_dap_mutex` 或调用 `e528h_arbiter_*`。
3. **复用既有传输多路复用**：禁止向 `UART0` 裸塞未封装字节；必须通过 `BIN_CMD_*` 帧类型或 TCP 帧类型多路复用并保持向后兼容。
4. **控制任务与内存预算**：优先复用现有工作线程或编译期开关裁剪；未启用的实验/测试服务必须置于 `E528H_ENABLE_TEST_SERVICES`（或专用 Kconfig 开关）之后，不得进入默认 `main/CMakeLists.txt`。
5. **补齐自动化门禁**：
   - 在 `tests/firmware/` 新增覆盖资源冲突、DMA 耗尽回滚、拥塞背压与 SWD/流隔离、断连幂等与迟到回调拦截的离线单测（参考 `tests/firmware/test_service_resources.c` 与 `tests/firmware/fakes/serial_service.c`）。
   - 执行 `python -B tests/firmware/check_firmware_artifacts.py --forbid-symbol <disabled_symbol>` 核验默认生产 `.map` 中零测试符号残留且 `tcm_text_free_bytes >= 1880 B`。
