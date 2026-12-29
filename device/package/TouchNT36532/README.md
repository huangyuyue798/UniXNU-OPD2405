# TouchNT36532 — OPD2405 (OPPO Pad 3 / MT6897) NT36532 触控适配骨架

状态：**离线可编译验证的初始骨架（未上机）**。本目录是 `drivers/TouchNT36532/README.md` 规格的代码落地，
只放板级/控制器胶水；协议与触点处理复用上游 `ShengNovatekTouch`，HID 上报复用 `ShengHidInput`。
设计取舍、寄存器细节、风险与 `[VERIFY]` 清单见 `reports/p1-touch-design.md`。

## 文件

| 文件 | 作用 |
| :--- | :--- |
| `Opd2405TouchBoard.h` | 板级常量（SPI2/GPIO/IOCFG/坐标量程/方向开关）+ 纯函数 `opdTouchMapFromCore()`。无 IOKit 依赖 |
| `MtkSpi2.h` / `MtkSpi2.cpp` | MTK MT6897 SPI2 (`0x11012000`) PIO/FIFO 主控类：IPM 寄存器模型、1 MHz/9.6 MHz 分频、32 B 分块 + 每块 FINISH 中断、回环自测。仅依赖注入的 MMIO/延时回调，可宿主单测 |
| `Opd2405TouchProbe.cpp` | XNU 板级探针：`touch=1..4` 四阶段 + 触摸线程 + `native_touch_*` 全局量 + `native_touch_probe()` / `native_touch_set_sink()` |
| `tests/MtkSpi2HostTest.cpp` | 宿主单测：分频公式、PIO 分块（1..5417 B）、TX-only、超时、坐标映射 |
| `check-syntax.sh` | 容器内离线自检：宿主单测 + 固件解析 + 真实 arm64e XNU 头文件下 `-c` 编译探针/NvtProtocol/NvtTouchCore/NvtFirmware |

## 如何复用/包装 ShengNovatekTouch

`ShengNovatekTouch` **不是 C++ 类**，而是纯 C 的回调式接口（`/work/tools/refdefconfig/ShengNovatekTouch-main/`）：

```c
struct nvt_bus { void *ctx; int (*xfer)(void*, const uint8_t*, uint8_t*, size_t); void (*delay_ms)(void*, unsigned); };
struct nvt_chip { const struct nvt_bus *bus; uint8_t *scratch, *rxbuf; const struct nvt_map *map; ... };
int  nvt_identify(struct nvt_chip *);                 // 0x7FFF80<-0x5A + 6 字节芯片 ID（32 65 03 族）
int  nvt_fw_parse(struct nvt_fw *, const uint8_t *, size_t);   // OPD 24921 固件：16 分区、cascade=1
int  nvt_download_firmware(struct nvt_chip *, const struct nvt_fw *);   // ILM/DLM 下载 + CRC + boot_rdy
int  nvt_start_scanning(struct nvt_chip *, struct nvt_fw_info *);        // FWINFO + 自定义命令
int  nvt_peek_frame_header(struct nvt_chip *, uint8_t hdr[64]);          // 先 64 B 探针，避免空读
int  nvt_read_frame(struct nvt_chip *, uint8_t *frame);                  // 读 5417 B THP 帧
struct nvt_touch_core;  void nvt_touch_reset(...); int nvt_touch_process(..., struct nvt_contact *out, int max);
```

`QcomGeniSpi` 在 sheng 里提供的是 `geni_spi_transfer()`（经 `TouchProbe.cpp` 的 `busXfer()` 转成 `nvt_bus.xfer`）。
OPD2405 的替换方式就是在 **同一个位置** 换成我们的 C++ 类 `MtkSpi2`：

```cpp
// Opd2405TouchProbe.cpp 里已这样接线：
b->bus = { &b->spi, nvtBusXfer, nvtBusDelay };   // nvtBusXfer -> MtkSpi2::xfer()，失败返回 NVT_ERR_BUS
b->chip.bus = &b->bus; b->chip.scratch = b->tx; b->chip.rxbuf = b->rx;
nvt_identify(&b->chip); ... nvt_fw_parse(...); ... nvt_download_firmware(...); ... nvt_peek_frame_header(...)
```

要点：
- `nvt_bus.xfer(tx, rx, len)` 是 **一次 CS 保持的全双工/写-only 传输**（`rx == nullptr` 表示只写）；`MtkSpi2::xfer` 用 32 B FIFO 分块，每块 `CMD.ACT`/`RESUME`，块完成由 SPI2 级别中断（GIC SPI 244 → INTID 276）驱动 `onInterrupt()`，忙等由 `MtkSpi2Wait::wait` 阻塞等待。
- `MtkSpi2` **不是 IOService**：没有 provider 匹配、没有 IOMemoryDescriptor；MMIO 映射、`IODelay/IOSleep`、ISR 挂接全部在 `Opd2405TouchProbe.cpp` 用回调注入。这样它能在容器里用宿主 `clang++` 单测。
- 触摸线程只做两件事：等 GPIO9 有效电平（读 pinctrl DIN `0x10005200` bit9）→ 先 `nvt_peek_frame_header()` 验证 THP 头，再决定是否 `nvt_read_frame()`；**没有 announced edge 绝不读事件缓冲**，避免 `0xFD/0xFE` 看门狗。
- 触点坐标来自 `nvt_touch_process()`（NvtTouchCore 固定 30480×20320 基准），`opdTouchMapFromCore()` 统一缩放到 OPD2405 的 28000×20000（0.1 px）并按 `swap=1/inv_x=0/inv_y=1` 映射成横屏 2800×2000。`publish()` 用奇偶 `native_touch_seq` 发布 `native_touch_count/xs/ys/ids`，`ShengHidInput` 的 `NativeHidInput::touchSend()` 直接消费并调用 `native_touch_set_sink()` 注册的通知。

## 启动参数

| boot-arg | 默认 | 说明 |
| :--- | :--- | :--- |
| `touch=1|2|3|4` | 关 | 阶段：1 只读快照；2 引脚+SPI2 控制器；3 复位+芯片 ID/FW info；4 下载固件+扫描+发布触点 |
| `touch-hz` | `1000000` | SPI 目标时钟（100 k..9.6 M）；208 MHz 模块时钟下 1 MHz→CFG2 `0x00670067`，9.6 MHz→`0x000a000a`（≈9.45 MHz） |
| `touch-spi-src-hz` | `208000000` | 模块时钟假设值；若实机分频不对可用此覆盖 |
| `touch-spi-mode` | `0` | 强制 SPI mode 0..3（默认 0，与 NT36532 一致） |
| `touch-irq-active` | `0` | GPIO9 有效电平：0=低有效（mainline `IRQF_TRIGGER_FALLING` 推论），1=高有效（DT `0x2001`） |
| `touch-poll` | `0` | `1`=忽略 GPIO9，直接按 8 ms 节奏 peek 轮询（调试兜底，对应 mainline 100 Hz 轮询） |
| `touch-hid=1` | 关 | `ShengHidInput` 的触摸 HID 发布开关（与 `offline-hid-input=1` 配套） |

> 固件符号 `native_touch_firmware[]` / `native_touch_firmware_size` 由 `scripts/gen-touch-firmware.py` 从
> `novatek_ts_fw_24921.bin`（249,984 B，已剥 OPPO FwUp 80 B 头）生成 `NvtFirmware.c` 提供；缺失时阶段 4 报 `-2` 并停在下载前。

## lead 集成最小步骤（建议，不在本目录改 board.toml/configs）

1. 取得上游两个组件：`drivers/ShengNovatekTouch`（`NvtProtocol.c/.h`, `NvtTouchCore.c/.h`）与 `drivers/ShengHidInput`（`NativeHidInput.cpp`），
   在 `board.toml [components] include` 中加入 `"ShengNovatekTouch"`、`"ShengHidInput"`（以及后续新的 `"MtkSpi2"` 组件 id，如需目录化）。
2. 新建归档配方（可仿 sheng `scripts/build-gop-legacy-display-27.py` 的 `compile_cpp/compile_c` 复用 XNU compile record），编译：
   `NvtProtocol.c`、`NvtTouchCore.c`、`NvtFirmware.c`（`gen-touch-firmware.py` 生成）、`MtkSpi2.cpp`、`Opd2405TouchProbe.cpp`、`NativeHidInput.cpp`
   以及 `HidInputProbe.cpp`，输出 `libOpd2405Touch.a` 到 `[kernel] archives`，并把 `-Wl,-force_load,...` 加到 `CONFIG_XNU_EXTRA_LD_ARCHIVES`（或效仿 sheng 的 `input_objects` 列表）。
3. `ShengHidInput` 适配（必须）：`NativeHidInput.cpp:357` 的 `transformCoordinate(...,30480/20320)` 改为 `28000/20000`；
   `NativeHidInput.cpp:99` 的 `kEdgeX/kEdgeY` 从 3048×2032 改为 2800×2000 比例；`displayUUID` 算法与 label（`builtin-display-container`）保持与 framebuffer `IOMFBUUID` 完全一致。
4. 启动调用：在显示晚期初始化（`native_legacy_display_late_probe` 或 OPD 的 P4/P0 后置钩子）里调用 `native_touch_probe()` 与 `native_hid_input_probe()`，
   并在 `kernel_args` 加 `touch=4 touch-hid=1 offline-hid-input=1`（先 `touch=1/2/3` 分阶段上机）。
5. 固件清单：`proprietary-files.txt` 记录 `FW_NT36532_HUAXING.img` 与剥头后的 `novatek_ts_fw_24921.bin` 的 SHA-256。
6. 可选：若上机实测 THP 头无效而 point-data 帧有效，按设计文档 §5 的 fallback 方案切到 109 B point-data 解析（当前骨架未实现该 fallback）。

## 自检

```sh
# 容器内（opd2405-build）：
/work/unixnu-opd2405/package/TouchNT36532/check-syntax.sh
```

最近一次结果见 `reports/p1-touch-design.md §8`。
