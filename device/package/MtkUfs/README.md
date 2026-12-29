# MtkUfs — OPD2405 (MT6897) UFSHCI 驱动骨架（P2）

状态：**离线骨架（已通过容器内语法/对象编译与宿主机单测，未链接进完整内核、未上真机）**。
设计依据与完整硬件清单见 `reports/p2-ufs-design.md`；硬件规格见 `drivers/MtkUfs/README.md`。

## 文件

| 文件 | 作用 | 容器验证 |
| :--- | :--- | :--- |
| `MtkUfsPlatform.h/.cpp` | MT6897 UFSHCI 常量、标准/MTK 私有寄存器、HCE 接管、UIC/DME、链路状态判定、REFCLK 握手、UTR 队列停止/启动。无 IOKit 依赖。 | `clang++ -std=c++17 -Wall -Wextra -Werror -c` 通过 |
| `MtkUfsGpt.h/.cpp` | 标准 GPT 头/分区表解析（CRC32、UTF-16 名字）、OPD2405 固定几何（LUN2、header@LBA1、entries@LBA2、first usable=8、misc@LBA8、4 KiB 块）、userdata 窗口边界检查。 | 同上，通过 |
| `MtkUfsTransport.h/.cpp` | UTRD（32 B）/PRDT（16 B，≤64 项、≤256 KiB/项、≤1 MiB/命令）/Command UPIU/NOP/Query 的打包与 Response 解析，SCSI CDB 填充。 | 同上，通过 |
| `MtkUfsDriver.cpp` | IOKit `NativeUfs : IOService` 骨架：mapPhys(0x112b0000, 0x3000)、`native-ufs-probe`/`native-ufs-root` 开关、HCE/DME/链路诊断日志、`armcpu_spi_attach` INTID 200、诊断导出变量。**不发布 IOMedia**。 | 用 XNU `IOPlatformExpert.cpo.json` 编译（clang-24，arm64e-apple-ios27.0，`-Werror`）通过 |
| `tests/MtkUfsPlatformTests.cpp` | 宿主机单测：假 MMIO 设备驱动 HCE/DME/LINKSTARTUP/REFCLK/队列流程，GPT LUN2 几何，UTRD/UPIU 布局。 | `159 checks, 0 failures` |
| `../../scripts/build-mtk-ufs.py` | 设备侧归档配方：用 XNU 编译记录编译上述 4 个 `.cpp`，产出 `build/sheng-ufs/libShengUfs.a`（`CONFIG_XNU_NATIVE_UFS=y` 时被 `build-xnu-4k-baseline.sh` 自动 force-load）。 | 容器内运行通过，产出 4 objects / 330,752 B 归档 |

## 硬约束（写死在代码里，见 `MtkUfsPlatform.h`）

- **禁 MCQ**：只用 legacy SDB（`UTR*` 表）；不写 `0x2800` 起的 MCQ 寄存器。`kEnableMcq=false`。
- **禁 Hibern8 / 链路电源切换**：不写 AHIT；`uicCommand()` 在最低层拒绝 `DME_HIBER_ENTER/EXIT`、`DME_POWEROFF/ON`、`DME_RESET/ENABLE/ENDPT_RST`、`DME_TEST_MODE`；`dmeSet(PA_PWRMODE)` 直接返回 `Forbidden`。
- **接管固件状态，不 reset 控制器**：不写 MTK 时钟/复位/PHY/regulator 寄存器；`HCE` 已为 1 时只等就绪，`HCE=0`（LK 交棒状态）时按 Linux 顺序 `XOUFS_CTRL(0x140) |= 0x80` → `HCE=1` → 等 `HCE=1 && HCS.UCRDY`。
- **`regulator_ignore_unused` 必须进 cmdline**：XNU 侧无 regulator 框架、绝不为 `mt6363_vemc` 做 gate；该参数由 UEFI/Linux 共用 cmdline 承载，驱动只在日志里提醒。
- **OPD2405 存储几何**：GPT 在 **LUN2**（不是 ShengUfs 写死的 LUN0），`misc` 起始绝对 LBA 8，逻辑块 4 KiB；不解析 Sheng 私有 `SHNGROOT` manifest。
- **不启用 WriteBooster / 时钟缩放**（主线 CG179 实机结论），不实现 START_STOP / 电源状态切换。

## 当前驱动行为

`MtkUfsDriver.cpp` 默认（无 boot-arg）不触碰任何 MMIO。需要以下参数才工作：

| boot-arg | 行为 |
| :--- | :--- |
| `native-ufs-probe=1` | 只读快照：`CAP/VER/HCPID/IP_VER/IS/IE/HCS/HCE` |
| `native-ufs-probe=2` | 追加 HCE 接管、`DME_GET(PA_TxGear/PA_RxGear/PA_HSSeries/PA_PWRMODE)`、MTK probe 状态、挂接 INTID 200 并开 `IE.UTRCS` |
| `native-ufs-probe=3` | 追加：链路非 FAST/FASTAUTO 时显式尝试 `DME_LINKSTARTUP`（先清 `VS_SAVEPOWERCONTROL` bit6、`VS_UNIPROPOWERDOWNCONTROL=0`） |
| `mtk-ufs-linkstartup=1` | 允许 `probe=2` 也尝试 LINKSTARTUP（默认只报告 `link is not FAST/FASTAUTO`） |
| `mtk-ufs-refclk=1` | DME 读失败时尝试 `REFCLK_CTRL(0x144)` 请求/应答握手（3000 µs 超时）后重读链路 |
| `native-ufs-root=1` | 预留根设备入口：当前只做上面的 HCE/链路诊断并打印 “root storage path is not implemented”，**不发布任何块设备** |

选择 `NativeUfs` 类名不是随意：`repos/UniXNU-main/patches/xnu/native-aes-personality.patch` 在 `XNU_NATIVE_UFS=1` 时注册的 personality 正是 `IOClass=NativeUfs`（`IOPlatformDevice` 与 `IOPlatformExpertDevice` 各一条）。`build-mtk-ufs.py` 把归档写到 `build/sheng-ufs/libShengUfs.a`，因此**不需要修改** `build-xnu-4k-baseline.sh`、`build-arm-driver.py` 或任何 `repos/UniXNU-main` 脚本。

## 验证命令（容器 `opd2405-build` 内已执行）

```sh
# 1) 纯 C++17 语法/对象编译 + 宿主机单测
cd /work/unixnu-opd2405/package/MtkUfs
for f in MtkUfsPlatform.cpp MtkUfsGpt.cpp MtkUfsTransport.cpp; do
  clang++ -std=c++17 -Wall -Wextra -Werror -O2 -c "$f" -o "/tmp/mtkufs-verify/${f%.cpp}.o"
done
clang++ -std=c++17 -Wall -Wextra -Werror -O2 -I. tests/MtkUfsPlatformTests.cpp \
  MtkUfsPlatform.cpp MtkUfsGpt.cpp MtkUfsTransport.cpp -o /tmp/mtkufs-verify/tests
/tmp/mtkufs-verify/tests
# -> MtkUfs platform tests: 159 checks, 0 failures

# 2) 用 XNU 编译记录（arm64e-apple-ios27.0，clang-24）编译 4 个源文件并归档
python3 /work/unixnu-opd2405/scripts/build-mtk-ufs.py \
  --tree /work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree \
  --out /tmp/mtkufs-script-out
# -> MtkUfs: wrote /tmp/mtkufs-script-out/libShengUfs.a (330752 bytes, 4 objects)
```

## 下一步（按顺序）

1. 按 `reports/p2-ufs-design.md §6` 的清单由 lead 合并 `configs/opd2405_defconfig` 与 `board.toml`（本目录未改它们）。
2. 在真机/下一次内核构建里先只跑 `native-ufs-probe=1` / `=2`，把日志里的 `CAP/VER/IP_VER/HCE/HCS/DME` 实测值回填设计文档 §7；确认 HCE=0 交棒时链路是否仍可被 DME 访问（最大未知）。
3. 传输层移植：从 ShengUfs `RootTransportLayout.h` / `RootCommands.h` 的槽位与 `hostIssue/hostAwait` 迁入 DMA 槽池（请求表独立 WC 页、32 槽）、`stopTransferQueue/startTransferQueue`、NOP OUT、`REPORT LUNS`/`INQUIRY`/`READ CAPACITY(10)`，读取 LUN2 GPT 并核对 `misc` first LBA=8。
4. `IOBlockStorageDevice`（参考 Sheng `NativeUfsBlock`，`NativeUfs.cpp:2457`）发布 GPT 分区 IOMedia；OS 分区只读、`userdata` 有界写；接 `[userdata]` 窗口后做重启持久化验收。
