# 全外围硬件开发路线图与分项验收矩阵

[![Language: English](https://img.shields.io/badge/Language-English-blue)](PERIPHERAL_ROADMAP.md)
[![语言: 简体中文](https://img.shields.io/badge/语言-简体中文-red)](PERIPHERAL_ROADMAP.zh-CN.md)

**语言 / Language：** **[English](PERIPHERAL_ROADMAP.md)** | **[简体中文](PERIPHERAL_ROADMAP.zh-CN.md)**

> **项目总目标**：把 OPPO OPD2405 上的**全部硬件外设**在 macOS 27.3 下做到驱动完善、稳定可用——绝不止步于点亮屏幕和能触控。
> **数据来源**：实机采集包 `collected/OPD2405_live`（2026-12-22 真机 `getprop`、`getevent`、`power_supply`、`AudioFlinger`、DTB 节点列表）与已核实的原厂 DTB 分析（`panel-opd2405-nt36532.c`、`panthor_devfreq.c`、`mt6897.dtsi` 等）。凡精确芯片型号或 I2C 地址尚未从原厂完整 DTB/HAL 确认的，明确标注 **待核实（TO VERIFY）**，绝不瞎猜。

## 推荐推进顺序（按安全与依赖关系，而非按重要性排）

1. **基础先行（已完成/进行中）**：8 核 CPU SMP（G1 已过）→ UFS 存储与落盘（已通）→ WindowServer 软件合成（G2）→ 真桌面上屏（G3）→ 手指触控（G4）。
2. **桌面立即可用性（真桌面上屏后优先）**：原生面板时序与背光亮度调节、手写笔、实体音量/电源键与 Pogo 外接键盘、温度传感器监控。
3. **平板必备外设**：电池电量计与基础安全 USB/PD 充电、扬声器/麦克风/耳机音频、USB-C 数据、Wi-Fi（在原生 CONSYS Wi-Fi 研发期间，开发调试阶段允许临时用 USB 网桥/USB 网卡传包，但**临时方案不算最终原生驱动完成**）。
4. **长周期高难度子系统（离线研究提前做，真机集成稳着来）**：原生 CONSYS Wi-Fi 与蓝牙、67W SuperVOOC 快充、休眠唤醒（suspend/resume）与电源管理、原生 GPU Metal 栈（Phase II）、摄像头/CamISP/闪光灯、全套传感器。

---

## 外围硬件矩阵（已核实参数、当前状态与分项验收标准）

| # | 外设子系统 | 已核实的硬件事实（地址、总线、固件、参数） | 当前状态 | 目标验收标准 |
|---|---|---|---|---|
| **1** | **面板、原生显示时序与 GOP 桥接** | 面板型号 `oplus24921_nt36532w_2800_2000_dual_dsi_vdo_144hz_csot`（华星光电 CSOT 11.61" LTPS）。双 DSI 视频模式，每链路 4 lanes，DSC 8bpp，RGB888 24bpp，每链路 1400×2000。**120Hz 时序**：`clock=807045 kHz`，H `2800 / 2970 / 2998 / 3024`，V `2000 / 2026 / 2028 / 2224`（hskew=1）。**144Hz**：`931104 kHz`（约 2.79Gbps/lane，**需要提高 DVFSRC 电压**）。寄存器：`dispsys` `0x14000000`/`0x14200000`（`0x14400000`/`0x14600000`），DSI0 `0x1400d000`（INTID 400），DSI1 `0x1420d000`（INTID 444）。 | 早期 fbcon 与 GOP 扫描输出可用，`OpdGopDisplay` 已链入内核。WindowServer 像素链（G2→G3）被上游 OD `libinfo` 阻塞。 | G3：内屏显示真实 WindowServer 帧（无假桌面）。后续原生 DPU/DSI 驱动：稳定 120Hz（以及验证电压后的 144Hz），色彩格式/stride 正确、旋转正常、无撕裂，从 GOP 平滑交接不闪回控制台、不颜色反转。 |
| **2** | **背光与自动亮度** | 双 **KTZ8866** LED 背光驱动芯片，走 I2C：主路 **`i2c6@0x11`**、从路 **`i2c11@0x11`**（来自同机主线 bring-up 资料；DT 另有 `disp_pwm0@1100e000` 节点和 `backlight-cooler` 散热节点）。 | 尚未做 macOS 亮度调节（早期控制台亮度固定）。 | 亮度接口能平滑改变内屏实际亮度（主从两路背光均衡、低亮度无闪烁）；macOS 设置/DisplayServices 亮度滑条可用；ALS 光感核准后接入自动亮度。 |
| **3** | **手指多点触控（NT36532 TDDI）** | SPI2 `0x11012000`，compatible `novatek,nf_nt36532`；**OPD2405 时钟限制为 1 MHz**（tb375fc 用 9.6 MHz）；候选 reset GPIO60 / IRQ GPIO9（`opd2405.dts` 标了 `VERIFY`，须对照原厂 DTB 确认）。固件 `/odm/firmware/tp/24921/FW_NT36532_HUAXING.img`（另有 FAE/TEST/LIMIT 版本）。ColorOS 下手指设备 `touchpanel`（`/dev/input/event2`）：10 个 MT slot（0–9），X 量程 `0–19999`，Y 量程 `0–27999`，带 tracking ID。 | 驱动源码（`MtkSpi2.*`、`Opd2405TouchProbe.cpp`、板级头文件与测试）位于 `device/package/TouchNT36532/`。尚未做 G4 门禁验证。 | G4：SPI 1MHz 下正常读出芯片 ID 与 report descriptor；先确认 GPIO 中断线干净再开 `touch-edge-hook`；10 指触控事件进入 macOS HID/WindowServer 且四角映射精准；连续触摸 ≥5 分钟 0 中断风暴、0 掉核。 |
| **4** | **主动手写笔（Pen）** | 独立输入设备 `touchpanel_pen`（`touchpanel_pen_phys_main`）：`BTN_DIGI`、`BTN_TOUCH`、`BTN_STYLUS`、`BTN_STYLUS2`，压力 `0–16383`，悬停距离 `ABS_DISTANCE` `0–1`，倾角 `ABS_TILT_X/Y` `−60..+60`，X/Y 量程 `0–19999`/`0–27999`。原厂属性 `paint.pencil.sound.default.status=1` 表明原厂支持手写笔功能。 | ColorOS `getevent` 已确认接口；macOS 侧未开始。 | 笔尖移动/悬停/侧键映射到 macOS 指针事件且坐标准确；压力与倾角通过 IOKit/HID 属性提供给上层应用；合理的防手掌误触处理。 |
| **5** | **实体按键、Pogo 接口与震动马达** | `mtk-pmic-keys`（`KEY_POWER`、`KEY_VOLUMEUP`）；`mtk-kpd`（`KEY_VOLUMEDOWN`）；**`pogo_wakeup`**（input vendor `8286`、product `8002`，上报 `KEY_POWER` 及 `0x028e`/`0x028f` 码）与 `touchpanel_kpd`——证明有 Pogo 配件/外接键盘唤醒通路。震动马达：`AudioFlinger` 报 `Vibrator infos(size=0)`——震动执行器具体通路（PMIC/GPIO/震动 IC）**待从 DTB 核实**。 | 尚未接入 macOS HID/按键处理。 | 音量加减调节系统音量且按键消抖正常；电源键触发息屏/唤醒且长按安全处理（不意外触发 panic/复位）；Pogo 外接键盘识别、打字、热插拔和唤醒正常。若确认有震动马达硬件：按键/触控反馈震动可用。 |
| **6** | **音频播放——四扬声器与智能功放** | 声卡 **`mt6897-mt6368`**（MT6368 codec + MT6897 AFE）；3 颗 Awinic **`aw882xx_smartpa`** 智能功放（`persist.audio.awinic_reverse_channel=true` 对应声道布局，四扬声器声学系统）。ColorOS 实测 `AudioFlinger` 混音线程 `AudioOut_D` 为 48 kHz、PCM32，输出设备 `AUDIO_DEVICE_OUT_SPEAKER`。DT 有 `audio-sram@11059000` 和 `audio_dsp` 分区。 | macOS 下未实现（`coreaudiod` 尚无硬件输出设备）。 | 通过 AppleHDA/IOAudio2（或兼容音频驱动族）发布 CoreAudio 设备；48 kHz 下扬声器播放测试音/音乐干净不失真、左右声道/空间映射正确；遵守智能功放喇叭保护与热限制，绝不超功率烧喇叭。 |
| **7** | **音频采集——麦克风与耳机** | 内置麦克风阵列挂在 `mt6897-mt6368` 下（麦克风数量/通道映射待从 `audio_parameter_parser`/DT 核实）；**`mt6897-mt6368 Headset Jack`** 输入设备带 `SW_HEADPHONE_INSERT`、`SW_MICROPHONE_INSERT`、`SW_LINEOUT_INSERT` 插拔开关，以及线控按键（`KEY_VOLUMEUP`、`KEY_VOLUMEDOWN`、`KEY_PLAYPAUSE`、`KEY_VOICECOMMAND`）。 | 未开始。 | 录音应用可录到清晰人声且增益正常无削波；插入耳机触发插孔检测并正确切换输入/输出路由；线控加减音量与播放暂停可用；系统麦克风权限与指示灯行为正常。 |
| **8** | **Type-C 音频与配件切换** | Type-C 音频开关芯片 **`fsa4480`**（硬件清单已确认）；`extcon-usb` 节点。 | 未开始。 | 插入 Type-C 音频配件时通路切换正确；USB 数据角色与音频配件模式互切不会导致 USB 枚举损坏或音频时钟错乱。 |
| **9** | **Wi-Fi（CONSYS_MT6897）** | 联发科 CONSYS 无线子系统 `18000000.wifi` / `consys@18000000`、`connfem`（射频前端模组）、`connscp`。Wi-Fi **6（802.11ax）、2×2 MIMO、160MHz**；ColorOS 下有 `wlan0` 与 `p2p0` 接口。**固件在独立的 `connsys_wifi` A/B 分区里，不在 `/vendor/firmware`**（硬件清单已实锤）。 | macOS 未开始。 | 从本地合法提取的分区转储加载固件启动 CONSYS 不崩协处理器；macOS 网络接口出现并能扫描 SSID；WPA2/WPA3 连接与 DHCP 获取 IP 成功；iperf3 吞吐测试稳定，断连/休眠后可重连。 |
| **10** | **蓝牙 5.4（CONSYS）** | 同属 CONSYS 子系统（`bt@18000000` 节点）；蓝牙 5.4，原厂属性启用 A2DP、HFP、HID、GATT、LE Audio 等 profile；A/B 表有 `connsys_bt`/`connsys` 相关固件分区。 | macOS 未开始。 | 蓝牙固件正常启动并返回 BD_ADDR 和版本；macOS 设置中能搜索并配对 BLE/经典蓝牙外设（键盘、鼠标、耳机）；蓝牙耳机 A2DP 音频输出可用且延迟合理；无反复固件看门狗复位。 |
| **11** | **GNSS 定位与 FM 收音（CONSYS）** | 属性中存在 GNSS/AGPS/NMEA 配置（`persist.log.tag.agps`、NTRIP 配置）；A/B 表有 `connsys_gnss` 分区；DT 有 **`fm@18000000`** 节点（注意：该平板 SKU 是否实际焊接/启用了 FM 收音芯片**待核实**）。 | 未开始。 | GNSS（若确认本机有 GNSS 射频与天线）：测试程序能解析 NMEA 并在室外取得真实定位。FM 仅在确认硬件存在后立项，否则如实标记 N/A。 |
| **12** | **电池电量计与电源信息上报** | MT6375 电量计节点 `mtk-gauge`、`mtk-battery`、`battery`（`oplus,chg_gki`）；型号 `oplus battery`，Li-ion，标称约 9230mAh / 典型 9520mAh（3.91V）。ColorOS 实读：电量 `91%`，电压/电流（`Charge counter 7866000` µAh，`PhoneTemp` 22.0°C，电池温度 20.2°C）。PMIC MT6375 在 `i2c-5` 地址 `0x34`（`11f01000.i2c:mt6375@34`）。 | macOS 未实现（`pmset` 无电池源数据）。 | 通过 IOKit `IOPMPowerSource`（或兼容 AppleSmartBattery provider）准确上报电量百分比、mV 电压、mA 电流（充放电正负号正确）、电池温度与循环/健康信息（可得范围内）；`pmset -g batt` 与真实状态一致且随负载动态刷新。 |
| **13** | **充电、SuperVOOC 与 PMIC** | 主充电 `primary_chg`（`mt6375:chg`），主从直充与电荷泵分压通路：`mtk-master-charger`、`mtk-slave-charger`、`mtk-mst-div-charger`、`mtk-slv-div-charger`；**SC8547A** 电荷泵；**67W SuperVOOC**（独立 VOOC 固件 `/odm/firmware/fastchg/22113/oplus_vooc_fw_op10.bin`，热配置 `charging_thermal_config_default.txt`、时间配置 `charge_time_config.csv`）；`oplus_charger_hal_service` 与 `lk-charger` 存在。 | 当前依赖 LK 默认充电状态；macOS 无充电器驱动。 | **阶段 A（基础）**：USB/PD 充电正常，识别电源类型/电流且不超默认安全电流。**阶段 B（SuperVOOC）**：正确执行 VOOC 协议握手、线缆与电流协商，严格遵守充电热配置与时间曲线（**绝不绕过充电温控**，防电池过热风险）。插拔切换干净无电压跌落重启。 |
| **14** | **热管理与 CPU/GPU 动态调频（DVFS）** | 温度/散热冷却与节流 DT 节点：`cpu-power-throttling`、`gpu-power-throttling`、`backlight-cooler`、`charger-cooler`、`low-battery-throttling`；PMIC/电池温度读取已验证。CPU 1+3+4 A715/A510 多档调频；GPU working table 共 **6 档** `{950, 880, 800, 610, 430, 350} MHz`（`idx=5` 是 **350MHz**）。GPU 为 `dual-buck=<0>` 单降压域——向 `TARGET_STACK(2)` 提交或盲目拉高档位曾导致 **PMIC 无日志硬掉电**（`panthor_devfreq.c` 记载）。 | 当前 GPU 测试锁在 `idx=5`（350MHz）安全档；CPU 用平台默认频率策略；macOS 温控策略未启用。 | macOS 下能读取各热区温度；达到温度阈值前温控节流策略及时介入；CPU DVFS 随负载升频、空闲降频；GPU OPP 在核对电压/频率配对后按 `target=1` 安全小步升档，全程**零 PMIC 掉电**且结温受控。 |
| **15** | **休眠、唤醒与待机功耗（suspend/resume）** | PSCI SMC（`method="smc"`）经 `xun` hypervisor 转发/截获；有 `mcupm@c070000` 电源管理协处理器节点和 ColorOS `system_suspend`。**关键注意**：`smc` 的 `SYSTEM_RESET`（`0x84000009`）会被 `xun` 在 EL2 截获并卡死——所以休眠唤醒和复位路径**必须查清 `xun` 对哪些 PSCI 调用实际转发、哪些截住**，不能按裸机 ARM 语义想当然。 | macOS 休眠唤醒未打通（目前靠受控切槽回 `_a` 收尾）。 | 先查清 `xun` PSCI 调用支持矩阵；先做可靠的屏幕息屏/亮屏，再做整机 sleep：Wi-Fi/USB 干净挂起、可被电源键/触控/Pogo 可靠唤醒、唤醒后无 SError 无卡死，待机电流/掉电速度接近可用水平。 |
| **16** | **USB-C 数据与 USB host（XHCI）** | USB 控制器 **`11201000.usb0`**（实机属性 `sys.usb.controller`），`extcon-usb` 节点；Type-C 端口控制（`oplus,mms_wired`）与 `fsa4480` 音频开关。ColorOS 下 USB 配置为 `adb`。 | 目前只用过 ColorOS ADB；macOS XHCI/USB-C 栈未验证。 | USB host 模式下 macOS 能稳定识别外接键盘、鼠标、U 盘、USB 有线网卡（`ioreg` 可见、HID/存储挂载正常）；CC 正反插识别正确，拔插不导致内核卡死。 |
| **17** | **前后摄像头与 LED 闪光灯** | DT 节点：`camera-camsys-ccu`、`camisp-l13-1`、`camisp-l13-2`、`camisp-l14-1`、`camisp-l14-2`；闪光灯节点 `flashlight-core`、`flashlights_dunhuang`。ColorOS 的 `camerahalserver` 与 `cameraserver` 服务在运行（`camera.disable_zsl_mode=1`、10-bit 相机属性存在）。具体 sensor 型号/分辨率**待从原厂 DTB 与 sensor 驱动库核实**。 | **未开始**（早期“camera-free shell”只是调试时不用摄像头拍屏幕做 OCR，**不代表平板没有摄像头**）。 | 离线先提取准确的 sensor 型号、I2C/CCI 地址、供电 LDO/稳压器与 MCLK 时钟；真机先做读 chip ID 与安全上下电时序。长期目标：在 macOS 内获得真实预览/拍照流（原生 CamISP 驱动或干净的 UVC/桥接通路——需诚实评估非 Apple ISP 接入 Apple 相机栈的巨大工程量），以及可安全控制的补光灯/手电（不引起电源轨异常）。 |
| **18** | **加速度/陀螺仪、光线、接近/霍尔传感器** | 短版 `nodes.txt` 未列全传感器子节点；ColorOS 有 `oplus_sensor_fb` 服务与 `persist.sys.oplus.sensor.*` 属性，说明传感器 HAL 在工作。具体加速度计/陀螺仪/ALS/接近传感器型号、I2C 总线与地址**待从原厂完整 DTB（sensorhub/scpf 节点）和传感器 HAL 库核准**。 | 未开始；严禁猜地址乱写。 | 先从完整原厂 DTB 提取 sensor 子节点与 sensorhub 固件/IC 清单 → 安全总线读确认。之后：加速度计方向数据驱动 macOS 屏幕自动旋转；环境光 lux 驱动自动背光；皮套霍尔事件可靠触发息屏/亮屏且无误触发。 |
| **19** | **APU / MDLA 算力与 hwrng（远期可选研究）** | DT 有 `apusys-apummu`、`mdla`、硬件随机数 `hwrng` 等节点。 | `hwrng` 可选；NPU 未开始（优先级排在核心外设之后）。 | 仅作低优先级远期研究项，未经你点名排序不占用核心外设开发精力。 |

---

## 所有外设驱动必须共同遵守的工程规则

1. **先搞清供电轨（regulator）与电源域**：联发科很多外设挂在 SPM/ATF SiP SMC 电源域开关后面（类似本机 UFS 用 ATF SiP SMC `0xC2000276` 上电的经验）。动 MMIO 之前必须确认该电源域归 LK、ATF 还是 PMIC 管——乱写未上电外设寄存器会直接触发 SError 或挂死总线。
2. **32 位 DMA 物理内存限制**：只支持 32 位寻址的硬件（Mali BO、不少联发科 DMA 引擎）必须用 `IOBufferMemoryDescriptor::inTaskWithPhysicalMask(..., 0x00000000FFFFFFFFULL, ...)` 分配并用 `getPhysicalSegment(offset, len, 0)` 逐页取物理地址，绝不能假设物理页连续。
3. **缓存一致性**：MMIO 映射一律 `kIOMapInhibitCache` 非缓存并配 `dsb` 屏障；DMA 共享内存要么用非缓存 PTE 属性（NC），要么显式做 `dc cvac` / `dc civac`；CSF/环形指令流必须对齐 **64B 缓存行**以匹配硬件前端预取器。
4. **PMIC 安全高于跑分参数**：绝不超出供电调压能力去拉 GPU/CPU OPP 或快充大电流。OPD2405 已有明确的“OPP 电压/电流超限导致 PMIC 无日志硬掉电”记录。
5. **保住 ColorOS 回退命根子**：所有有风险的硬件探针放在带超时上限的独立内核线程里跑（**0 死循环、硬件失败不 `panic`**），默认不带 boot-arg 时不动作（安全关闭），测试结束必须能自动回到 ColorOS `_a`。
