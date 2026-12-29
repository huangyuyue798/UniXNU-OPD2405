# Windows 侧快速上手（从零到可构建）

## 0. 前置条件
- OPPO Pad 3（OPD2405），电量 > 50%，已解锁 Bootloader（机主自行负责）。
- Windows 10/11 + PowerShell 5.1（本环境已确认可用）+ USB 数据线。
- 重要：**先备份** GPT / persist / nvram / 固件分区（改写分区不可逆）。

## 1. 安装 platform-tools
1. 下载 https://developer.android.com/studio/releases/platform-tools
2. 解压到 `C:\platform-tools`，把该目录加入 PATH（或记录完整路径）。
3. 验证：`adb version`、`fastboot version`。

## 2. 设备连接
1. 设置 → 关于平板 → 连点"版本号"开启开发者选项。
2. 开发者选项 → 打开 USB 调试。
3. USB 连接电脑，平板上授权"允许 USB 调试"。
4. 验证：`adb devices` 应显示 `<serial>  device`（不是 unauthorized）。

## 2.5 【最关键】先验证 Bootloader 解锁（决定项目是否可行）
OPD2405 公开证据显示多为锁定态、无官方解锁成功记录。**在做任何其它工作前先验证**：
```powershell
fastboot devices
fastboot getvar unlock_ability    # 记录返回值
fastboot flashing unlock          # 需机型支持 + 数据会清空，机主自行决定
fastboot boot <任意已签名镜像>     # 验证是否放行未签名镜像
```
- 若 `unlock_ability` 不允许且无法解锁 → **项目在本机不可行**，停止后续步骤。
- 若能解锁但 `fastboot boot` 拒绝未签名镜像 → 需改走写分区方案（风险更高，务必先备份）。
- 把三项结果记入 `docs/hardware-inventory.md`。

## 3. 采集（只读，不改设备）
```powershell
cd C:\path\to\工程包
powershell -ExecutionPolicy Bypass -File unixnu-opd2405\scripts\collect-opd2405.ps1 -OutDir C:\opd2405-kit
```
若 adb 不在 PATH：`-AdbPath C:\platform-tools\adb.exe -FastbootPath C:\platform-tools\fastboot.exe`。
若分区 pull 被拒：加 `-DumpViaDd`；仍失败需设备 root 或走原厂固件包解包。

输出：`C:\opd2405-kit\{props,cpu,memory,storage,display,touch,power,audio,wireless,firmware,partitions,dtb,logs}\` + `manifest.csv` + `summary.json`。

## 4. 校验覆盖度
```powershell
powershell -ExecutionPolicy Bypass -File unixnu-opd2405\scripts\check-collected.ps1 -KitDir C:\opd2405-kit
```
目标：全部 REQUIRED 项 OK。缺失项按提示重采或从原厂固件包补。

## 5. 替换占位符
按 `docs/hardware-inventory.md` 的映射表，把采集值写入：
- `unixnu-opd2405/board.toml` 的 `[required]` 段；
- `unixnu-opd2405/dts/opd2405.dts` 的 `REQUIRED`；
- `UniXNU-mt6897-common/{soc.toml,configs/mt6897.config,dts/mt6897.dtsi}` 的 `VERIFY`；
- `uefi-opd2405/Resources/Configs/opd2405.toml` 的 `VERIFY`。
全部替换后，才把 `board.toml` 的 `example = true` 改为 `false`。

## 6. 构建（推荐混用）
- **WSL2 Ubuntu**：`defconfig`/`status`/kernel/package/firmware/bootimg（Linux 工具链）。
- **GitHub Actions macos-26 runner**：Xcode kernel、Data seed、`--skip-setup`、`seed-data-grow`（私有仓库、secrets 配置、产物下载即删）。
- 镜像下载到 Windows，用原生 fastboot 刷写，**不在 WSL 里刷机**。

## 7. 首次试错
```powershell
fastboot devices
fastboot boot <image>        # 内存启动，不写分区 —— 先验证这个
# 确认可启动后才：
# fastboot flash boot <image>
```
记录 `fastboot boot` 对未签名镜像是否放行（阶段 0 验收项）。

## 常见问题
- **unauthorized**：重新授权 USB 调试弹窗；必要时 `adb kill-server && adb start-server`。
- **adb root 失败**：用原厂固件包解包提取 firmware/分区，而非依赖 adb 读取。
- **分区 pull 失败**：加 `-DumpViaDd`；仍失败需 root 或工程模式。
- **12GB SKU**：需在 `start.s` 处理页表跨度（参考 tb375fc）。
- **144Hz 时序**：走 LK 预初始化 + GOP + DisplayID/IOAV，不走 EDID DTD。
