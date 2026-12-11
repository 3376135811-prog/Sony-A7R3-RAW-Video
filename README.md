# 索尼 α7R III 纯内存（`Pure-RAM`）`2.6K 12-bit RAW` 音画同步视频研发套件

**[English Documentation -> README_EN.md](README_EN.md)** · **[免责声明 / Disclaimer -> DISCLAIMER.md](DISCLAIMER.md)**

> [!CAUTION]
> **研究进度与硬件风险声明（使用前必读）**：本项目目前已完成主机 C11 仿真（`Test 1..37` + ASan/UBSan/TSan）、裸机 ARMv7 产物静态审计，以及在 **macOS 与 QEMU ARMv7 Linux（`armv7l`）** 上的原生双进程 Stage 2 协议环回、`dlopen` 宿主（含 `SPY_ONLY` Seqlock）与 `Test 21.2 / 36 / 37` 回归验证；**尚未在物理索尼 A7R3（ILCE-7RM3 v3.10）真机上实测运行**，也不包含任何越狱漏洞利用、Service Mode 绕过或进程注入工具。**切勿在日常主力机上测试未验证的底层硬件写入代码**，详情请见 **[DISCLAIMER.md](DISCLAIMER.md)**。

> **三句话看懂本项目（二期开发套件）**：
> 1. **做什么？** 基于对 A7R3 (`v3.10`) 固件与传感器的逆向分析，设计并离线验证了一套通过传感器原始 **2.6K 12-bit 压缩 RAW 视频（`2656×1536` 全画幅宽、`97.81 MB/s`）+ `48kHz` 立体声同步录音** 写入 UHS-II V60/V90 SD 卡的 Clean-Room 架构与 C11 引擎，同时保持实时取景与自动对焦通道不受干扰的蓝图设计。
> 2. **为什么采用纯内存路线？** 设计严格限制在运行内存（`/tmp_bt` 与预留空间假设）与 SD 卡内，**不改写任何 `/dev/nflash*`、`/etc`、`/usr` 闪存分区且零 `.text` 代码补丁**，期望断电拔电池后即可清空易失状态；但在真机核实 LIRO 内存归属与平台加载接口前，仍须严格在备用机验证恢复路径。
> 3. **你现在就能直接运行和体验什么？** 仓库内置 **1:1 可交互《A7R3 2.6K RAW 虚拟相机桌面工作台》**、**`100+ fps` 批量 CinemaDNG 无损解包与 SD 卡巡检工具**、**主机 C11 硬件在环（HIL）仿真测试台**、**ARMv7 Linux QEMU 自动化测试套件** 与 **全套 11 份逆向工程与上机熔断报告**——一行命令即可在电脑上用你自己的 `.ARW` 照片模拟录制并导出达芬奇 `.cinemadng` 有声视频！

---

## 本仓库（Gen-2）与传统改刷方案、一期研究的核心区别

| 维度 | 传统改刷固件路线 (`Flash Patch`) | 一期可行性档案 (`v1 Research`) | 🔥 本仓库二期架构 (`Sony-A7R3-RAW-Video`) |
| :--- | :--- | :--- | :--- |
| **安全性与可逆性** | 需改写 `/system/av-cam.bin` 闪存，易与 `WBI` 休眠快照冲突导致变砖 | 仅静态图纸，未闭环跨核挂载方式 | **100% 纯内存（Pure-RAM）+ 零 `.text` 指令修改**，重启即恢复原厂 |
| **跨核架构认知** | 误以为 Linux 与 RTOS 物理隔离需刷固件 | 尚未拆解 Linux 内核模块 | **拆解 `/kmod/liro.ko`（`Linux ITRON` 内核线程）与 `ORIL` `875.7 KiB` 静态尾窗**（运行期归属与缓存完成语义仍待备用机实证，见 `docs/10`） |
| **写卡性能路径** | 若走 Linux 用户态（无 NEON 的 Cortex-A5 + 慢速 IPC）必卡死丢帧 | 仅定位 `FileWriteDirect` 入口 | **设计 `64 帧环 + 8 帧批写` 无锁 SPSC**，`64 % 8 == 0` 消除环尾折断（已通过离线 HIL 与 QEMU Stage 2 环回） |
| **机内同步录音** | 无音频或音画分离 | 待逆向状态 | **闭环 `CODEC A` `48kHz 16-bit 2ch .WAV` 伴生直录**，达芬奇导入自动音画合一 |
| **开发者交付物** | 分散笔记 | 7 份早期逆向报告 + 单画面解包脚本 | **1:1 虚拟相机工作台 + C11 机内引擎 + `v3.10` HAL/链接脚本 + `SPY_ONLY` 遥测 + QEMU ARMv7 套件 + 11 份逆向/审计/熔断报告** |

---

## 目录

- [一、二期架构五大核心技术突破](#一二期架构五大核心技术突破)
- [二、全链路硬件与双环音画同步蓝图](#二全链路硬件与双环音画同步蓝图)
- [三、全档位视频规格矩阵与隐藏的 8-bit 4:2:2 彩蛋](#三全档位视频规格矩阵与隐藏的-8-bit-422-彩蛋)
- [四、30 秒上手：实测带同步音轨的 2.6K CinemaDNG 达芬奇调色](#四30-秒上手实测带同步音轨的-26k-cinemadng-达芬奇调色)
- [五、SDK 目录结构与全套 11 份逆向与审计报告索引](#五sdk-目录结构与全套-11-份逆向与审计报告索引)
- [六、当前验证状态、联调招募与合规声明](#六当前验证状态联调招募与合规声明)

---

## 一、二期架构五大核心技术突破

### 1. 拆解 `/kmod/liro.ko` 真身：同内核 SMP 线程模型与 `875.7 KiB` 静态布局假设
通过对 `nflasha15` 内核模块与 `kemco.txt` / `DmmConfig.bin` 的静态拆解（详见 [`docs/07`](docs/07-R3-3.10-Linux-LIRO-IPC-Memory-Bridge.md) 与严格证据边界审计 [`docs/10`](docs/10-R3-3.10-LIRO-Memory-Ownership-and-Cache-Audit.md)）：
- **同内核 Linux 线程架构**：`AV-CAM.BIN` 并非运行在外部独立芯片上，而是由 `/kmod/liro.ko`（`Linux ITRON`, `Linux 3.0.27 SMP`）创建 `kliro_%d` 内核线程运行。外层 `PL310` 缓存完成语义、`RWX` 页表权限与 `I-cache` 可见性目前仍标记为**未完全证实 / 待平台验证**。
- **静态空窗假设与 `:uc` DMA 池**：`av-cam.bin` 静态镜像末尾停在 `PA 0x047eb100`，距离 `kemco.txt` 预留上限 `PA 0x048c6000` 留有 `875.7 KiB`（`896,760 B`）静态间隙（运行期归属尚待备用机证实）；同时 `kemco.txt` 声明 `0x18800000` (`632 MiB`) 与 `0x80000000` (`14M + 242M`) 非缓存 (`:uc`) 池由 `/kmod/dmm.ko` 托管。
- **物理零拷贝写卡设计**：Linux 用户态拟通过 `libInfraMediaCommon.so` (`mcmn_buf_SetDirectFileArea`) + `libInfraFsys.so` (`Fsys_Write`) 走物理页 `ADMA2` 直写，持续写卡吞吐尚待备用机实测。

### 2. 零 `.text` 代码篡改的启停挂载机制（[`docs/08`](docs/08-R3-3.10-Sequence-Movie-and-WAV-Sync-Closure.md) & [`docs/09`](docs/09-R3-3.10-Target-HAL-ABI-and-Linker-Closure.md)）
- **可写 `.got` 与 `CamAif` 虚表协同**：在 `AV-CAM.BIN` 可写数据段定位到 `Sequence_Movie` 状态机族 **47 个 `.got` 函数指针槽位**（`VMA 0x64727e00–0x6472da00`）、Port 5 `DfeCamAif` 静态单例（`0x641FDC3C`, `GOT 0x6472E928`）及 `DFECore::CamAif` 虚表（`VMA 0x64691fd0`：槽 `+0x00` `0x63cd0371` 开启中断并置 `[+0x14]=1`，槽 `+0x08` `0x63cd02af` 置 `SubDma CTRL[0] En=1` 启动 `0xffff` 轮 3D 环形 DMA，槽 `+0x04` `0x63cd031f` 停 `CamRdc0+SubDma` 清 `En=0`、轮询等待 `STATUS[31] Run==0` 并屏蔽中断，槽 `+0x14` `0x63cd02cb` `IsEnabled` 与槽 `+0x18` `0x63cd02e9` `IsRunning` 提供停机静止硬判据）。全程无需改动一行只读 `.text` 机器码，且零 CPU 中断向量挂载。

### 3. 绝不跨环尾折断的无锁队列数学设计 + 掉电安全容器
- **零折断环形批写**：2.6K 净画面 `2656 × 1536 = 4,079,616 B`（`996 × 4096 B`，`23.98p / 25p` 分别约 `97.81 / 101.99 MB/s`），Split-OS 真机按完整传感器 VSYNC 4KB 对齐槽位 `4,096,000 B/slot`（`1000 × 4096 B`，含 6 行光学黑边与 448B 页尾填充，`23.98p / 25p` 写盘约 `98.21 / 102.40 MB/s`）分配 `32/64` 帧环形池，每攒满 `8` 帧（`31.25 MiB`）执行一次 `FileWriteDirect`。由于 `64 % 8 == 0` 且 `32 % 8 == 0`，每次落盘起始槽位均为 `8` 的倍数，**物理地址 100% 连续，永不发生环尾截断拆分**！
- **免疫异常断电**：针对相机 FAT/exFAT 文件系统在意外断电时目录项长度滞后的痛点，文件首部采用 `4096 B` 定长自包含 `A7R3CRAW` 头（记录宽高、槽帧字节数 `frame_bytes`、光学黑边裁切 `raw_lines/crop_y_lines`、非线性折线拐点 `0x7010` 与白平衡），即便录制中意外断电，电脑端按头部 `frame_bytes` 整帧扫描仍可无损救回已落盘画面。

### 4. `48 kHz 16-bit` 双声道 `.WAV` 零漂移伴生录音
- 视频模式下，音频前端 `ProISP` 原生将机身麦克风 / 数字热靴采集为 `48,000 Hz` 16-bit 双声道交织 `LPCM`（`CODEC A @ VMA 0x63679a50` 的 `[start_param + 0x04] = audio_lpcm_start`），码率仅 **`192 KB/s`**（占写卡带宽 `< 0.2%`）。顺手写入同名 `MOV00001.WAV`，经本套件解包后自动置入 `.cinemadng` 目录，**拖入达芬奇瞬间自动合成音画同步时间线**。

### 5. 跨端 Clean-Room C11 硬件协议头（[`include/a7r3_craw_protocol.h`](include/a7r3_craw_protocol.h)）
- 将机内 C/C++ 状态机与电脑端 Python/C 解包器共用的全部 `v3.10` 物理/虚拟地址宏、4KB `A7R3CrawHeaderV1`、44B `A7R3WavHeader44` 与无锁控制块 `A7R3CrawRingCtrl` 统一封装并通过 C11 `_Static_assert` 严格校验，方便社区硬件开发者直接 `#include` 对接。

---

## 二、全链路硬件与双环音画同步蓝图

```mermaid
sequenceDiagram
    participant UI as Tab 7 纯内存菜单 (im.elf)
    participant LIRO as LIRO 录制状态机 (kliro_%d)
    participant DFE as IMX251 + CamAif Port 5 (encType=2)
    participant AISP as ProISP LPCM0 (48kHz 16-bit 2ch)
    participant SD as Slot 1 UHS-II SDXC (ADMA2)

    UI->>LIRO: 开启 Pure-RAM cRAW 模式 (A7R3_REC_ARMED)
    Note over UI,SD: 用户按下机身 MOVIE 键
    LIRO->>SD: 创建 MOV00001.CRAW (4096B 头) & MOV00001.WAV (44B 头)
    LIRO->>DFE: 绑 Dmm 0x0321 (240MiB) 32帧 VSYNC 填充环, 调 vtable+0x00/+0x08 置 En=1 点火
    Note over DFE: SYNC0 (2688x1529) 照常驱动屏幕监看与眼控对焦!

    loop 硬件全自动双环运行 (A7R3_REC_RUNNING)
        DFE-->>LIRO: 零中断轮询 AifSubDma::GetCurAddr (0x63CCF4AB) -> write_seq++
        AISP-->>LIRO: AUDIO_ENC_SET_LPCM_WP -> 更新 lpcm_write_off
        alt (write_seq - read_seq) >= 8 (凑满 8 帧 4KB 对齐整块)
            LIRO->>SD: SetDirectFileArea + Fsys_Write 物理 ADMA2 零折断刷入 8 帧
            LIRO->>SD: 顺带追加 ~64 KiB 同步立体声 LPCM 至 MOV00001.WAV
        end
    end

    Note over UI,SD: 用户再次按下 MOVIE 键停录
    LIRO->>DFE: 调 CamAif vtable+0x04 停通道排空, 并校验 +0x14/+0x18 (En/Run==0) 与 FIFO==0
    LIRO->>SD: 排空环内余数帧、回填总帧数与 WAV 头长度并安全关句柄
```

---

## 三、全档位视频规格矩阵与隐藏的 8-bit 4:2:2 彩蛋

### 1. 前端 `cRAW` 直写甜点档位表（真 12-bit 传感器读出 + `encType=2` 微压）

| 规格档位 | `IMX251` 传感器底座 | 无损后裁切 / 槽对齐 | 有效视野 | 帧率 / 码率 | 存储卡要求与定位 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **🥇 2.6K 16:9 (`2656 × 1536`)** | `0x17/0x18` 原生 `2656×1542` | 仅裁 6 行光学黑边 (`996×4KB`) | **100% 全画幅宽** | 净画面 `23.98p / 25p` → **`97.81 / 101.99 MB/s`**；Split-OS 整槽 (`4,096,000 B/f`) 写盘 → **`98.21 / 102.40 MB/s`**（另加 `0.19 MB/s` WAV） | **主力档**：4KB 严整对齐；需持续实测写入 **`≥ 120–150 MB/s`** 的高持续 UHS-II V60 或 V90 卡（V60 标称 `60 MB/s` 保底档位在持续写盘时会掉帧） |
| **⚡ 2.6K 60p / 2.5K 120p 升格** | `0x26` 原生高速 `2656×1022` | `2560×1016` (`635×4KB` 32B对齐) | 全画幅 2.52:1 | `59.94p / 119.88p` → **`162.7 / 311.8 MB/s`** | 全画幅宽银幕 RAW 升格慢动作（60p 需 V90 卡，120p 突发环录） |
| **🎬 3.7K 电影宽幅 (`3680 × 1536`)** | `0x00` 全幅 `4032×2277` | 左切 `192 px` / 右切 `160 px` (`1380×4KB`) | **1.04× 近全幅宽** | `23.98p` → **`135.52 MB/s`** | 2.39:1 变形宽银幕甜点，单张 V90 卡稳定持续写入 |
| **📺 3.2K 16:9 (`3200 × 1792`)** | `0x00` 全幅 `4032×2277` | 左右各切 `416 px` (`1400×4KB`) | 1.20× 微裁切 | `23.98p` → **`137.49 MB/s`** | 高分辨率 16:9 进阶档，32B 块与 4KB 页双重严整对齐 |

### 2. 附赠硅片发现：为什么传统 10-bit 死刑、4K60p 无望，但 `8-bit 4:2:2` 有戏？
在对 `Imola` 编码器 90 行规格矩阵（`VMA 0x63e24ed0`）与 14 路 `RC`/`DST` 引擎（[`docs/05`](docs/05-R3-3.10-Bonobo-DFE-and-RCCT-10bit-DCE.md)）的终审中，我们还确认了三条重要硬件边界：
- ❌ **传统 10-bit YCbCr 彻底死刑**：实时视频缩放硅片 `RCH`/`RCV` 物理缺失 10-bit `DCE` 块压缩器（`caps & 0x800 == 0`），且编码器锁死 `BitDepth = 0` (8-bit)。
- ❌ **4K 60p MP4 硬上限锁死**：`Imola` H.264 硅片最高仅达 `Level 5.1`（吞吐上限约 `249 MP/s` = `4K 30p`），无法编码 `4K 60p` (`498 MP/s`)。
- ✅ **意外惊喜——硅片原生支持 `8-bit 4:2:2` (`Profile = 122`)**：`Imola` 硬件规格表原生内建完整的 **H.264 High 4:2:2 Profile (`0x7a`)** 行项，仅在 `CODEC V` 软件层被人为拦截为 `4:2:0`。这意味着除本仓库主打的 **`12-bit cRAW` 电影级路线** 外，未来还可衍生出低码率的 **`4K / 1080p 8-bit 4:2:2` 轻量日常路线**！

---

## 四、30 秒上手：实测带同步音轨的 2.6K CinemaDNG 达芬奇调色

无需安装任何第三方 Python 库（macOS / Linux 自动调用系统 `clang`/`gcc -O3` 编译原生 C 解码核，Apple Silicon 实测 **`100+ fps`**）。准备任意一张你自己的 A7R3 **“已压缩 RAW (`.ARW`)”** 照片即可立刻体验：

```bash
# 🔥 最爽体验方式：一键启动《1:1 索尼 A7R3 可视化虚拟相机工作台》（支持直接拖入你的 .ARW 照片实时取景录制！）
python3 tools/a7r3_virtual_camera_studio.py
# 启动后浏览器打开 http://127.0.0.1:8773 ，点击相机右上角红色 MOVIE 键即可录制并一键导出达芬奇 .cinemadng！

# 方式 A：一行命令编译全套 C11 仿真台 + 双进程 Stage 2 环回 + 离线 dlopen 宿主 + ARMv7 产物审计
make all test
# 产物输出于 build/：
#   - build/a7r3_liro_cave_v310.bin (46,841 B / 49,152 B RAM, LIRO VMA 0x647EC000 / PA 0x047EC000, SPY_ONLY @ 0x047ED000)
#   - build/a7r3_craw_tab7_ram.so   (73,076 B, 117 exports, DT_RELCOUNT=0, 零 NEON)
./build/hil_camera_bench \
  --donor-arw /path/to/your/DSC00001.ARW \
  --out-dir ./hil_out --frames 24

# 方式 B：在 QEMU 32 位 ARMv7 Linux (Alpine armv7l + GCC 14.2) 中原生编译跑测（需先安装 qemu）
make qemu-arm-test

# （或者方式 C：纯命令行快速模拟切片、巡检 SD 卡片段并可断点续传批量导出 .cinemadng）
python3 tools/a7r3_26k_craw_unpacker.py simulate \
  --donor-arw /path/to/your/DSC00001.ARW \
  --output ./hil_out/MOV00001.CRW

# 2. 巡检 SD 卡目录与单/全量导出为达芬奇 .cinemadng 14-bit 线性视频包（自动塞入同步音轨 MOV00001.wav）
python3 tools/a7r3_26k_craw_unpacker.py inspect --input ./hil_out
python3 tools/a7r3_26k_craw_unpacker.py unpack \
  --input ./hil_out/MOV00001.CRW \
  --output-dir ./MOV00001.cinemadng
python3 tools/a7r3_26k_craw_unpacker.py batch --input ./hil_out --output-root ./cinemadng_out
```

**DaVinci Resolve 导入与调色技巧**：
1. 直接把整个 **`MOV00001.cinemadng` 文件夹包裹** 拖入达芬奇媒体池——达芬奇会自动把 `.dng` 序列与包内 `MOV00001.wav` 合并为一条**自带双声道波形与首帧打板音的 `23.976p` RAW 视频片段**！
2. 进入【调色】页左下角 **Camera RAW（摄影机原始资料）**，将“解码使用”设为 **Clip（片段）**，即可无损拉回高光、重设色温（`2000K–50000K`）与曝光增益。

---

## 五、SDK 目录结构与全套 11 份逆向与审计报告索引

### 核心代码与协议层（Gen-2 SDK）
| 路径 | 说明 |
| :--- | :--- |
| [`tools/a7r3_virtual_camera_studio.py`](tools/a7r3_virtual_camera_studio.py) & [`src/a7r3_studio_bridge.c`](src/a7r3_studio_bridge.c) | **1:1 索尼 α7R III 可视化虚拟相机工作台**：支持机背 `MENU`/`Tab 7` 操控、`.ARW` 实时彩色冲印取景、`DDR1` 64 槽环形 DMA 透视、SD 慢卡掉速压测滑块与一键达芬奇合包 |
| [`src/a7r3_craw_recorder.c`](src/a7r3_craw_recorder.c) | **机内 C11 录制器核心引擎源码**：零标准库与零 `libgcc` 依赖（`-ffreestanding`），实现 `CamRdc` 四档 4KB 对齐裁切、`64/32` 帧无锁零折断 SPSC 消费、掉帧保护与 `48kHz .WAV` 循环池落盘 |
| [`src/a7r3_platform_r3_v310.c`](src/a7r3_platform_r3_v310.c) & [`linker/a7r3_liro_cave.ld`](linker/a7r3_liro_cave.ld) | **`ILCE-7RM3 v3.10` 真机双域安全绑定层与页对齐链接脚本**：严格隔离 `LIRO` 内核生产者（单入口 `a7r3_liro_producer_tick`、27 组 `DmmConfig` `:uc` 池分级回退与 `64->32->16->8f` 降档、8 段散聚 `ADMA2` 多池拼接、`SPY_ONLY` 只读遥测模式与 `4KB` 页对齐 Seqlock 快照、`Fail-Closed` `QUARANTINED`、休眠 `INACT` 复位、二次 L1 `DCIMVAC` + PL310 同步）与 `im.elf` 用户态消费者（动态 `'A:'..'Z:'` `Fsys_GetDriveLetter` 探测 + `8.3` `MOVxxxxx.CRW` 物理零拷贝 `ADMA2` 直写 + `/tmp` 闪存禁写保护），锁死 `PA 0x047EC000`（`RingCtrl @ 0x047EC040`, `SpySnapshot @ 0x047ED000`） |
| [`src/a7r3_tab7_addon.c`](src/a7r3_tab7_addon.c), [`include/a7r3_tab7_addon.h`](include/a7r3_tab7_addon.h), [`tools/build_camera_artifacts.py`](tools/build_camera_artifacts.py) & [`tools/verify_v310_firmware.py`](tools/verify_v310_firmware.py) | **原生菜单第 7 大类独立 Page 4（`A7R3_TAB7_CRAW_PAGE_INDEX = 4`，`proc_id 0x7F07..0x7F0A` `A7R3Tab7ItemSpec`，保留既有第 1–3 页菜单与 `0x7E57..0x7E61` 控制号隔离，便于单一 `.so` 合编）纯内存宿主模块、免外部链接器 ARMv7 ELF32 确定性构建器、`Stage 0–Stage 3` 分级自检、`SPY_ONLY` 用户态导出与 `v3.10` 固件只读交叉校验器**：直接产出 `a7r3_liro_cave_v310.bin`（`46,841 B` / `48 KiB` RAM，默认挂载 `ProcMsgSendYcPin::Execute` `0x6467B0D8 -> 0x63BFE933` 并带原指针熔断校验）与 `a7r3_craw_tab7_ram.so`（`73,076 B`，`117` 导出符号，8KB `/dev/mem` 映射，连续重定位表、`DT_RELCOUNT = 0`、零 `TEXTREL`、`/tmp_bt/craw_arm` 安全门控） |
| [`include/a7r3_craw_recorder.h`](include/a7r3_craw_recorder.h) & [`include/a7r3_platform_r3_v310.h`](include/a7r3_platform_r3_v310.h) | **平台抽象层 (`A7R3PlatformOps`)、逐指令核实的真机 AAPCS 函数指针表、`SPY_ONLY` 遥测与原生第 7 菜单页 (`Tab 7`) 控制 API** |
| [`include/a7r3_craw_protocol.h`](include/a7r3_craw_protocol.h) | **跨端共享 C11 硬件协议头文件**：含 `v3.10` 全部核实地址、27 组 `:uc` DMM 池常量、`A7R3CrawHeaderV1` (4096B)、`A7R3WavHeader44` (44B)、128B 双缓存行隔离控制块 (`PA 0x047EC040`) 与 4096B `A7R3SpyTelemetrySnapshot` (`PA 0x047ED000`) |
| [`tests/hil_camera_bench.c`](tests/hil_camera_bench.c), [`tests/stage2_shm_loopback.c`](tests/stage2_shm_loopback.c), [`tests/offline_tab7_host.c`](tests/offline_tab7_host.c), [`tools/run_qemu_arm_tests.py`](tools/run_qemu_arm_tests.py) & [`Makefile`](Makefile) | **全链路离线与 ARMv7 Linux 仿真测试套件**：包含主机 HIL `Test 1..37`（含 27 池回退/拼接、`SPY_ONLY` 只读遥测/并发 Seqlock、硬件 `En/Run/FIFO` 停录 Fail-Closed 隔离与 PAL/NTSC 描述符全矩阵）、跨进程共享内存 Stage 2 协议环回（7 项场景）、离线 `dlopen` Page 4 + `SPY_ONLY` 宿主与安全退场验证，以及 macOS **QEMU ARMv7 Linux (`armv7l`, GCC 14.2.0)** 一键自动编译跑测脚本（含 `Test 21.2 / 36 / 37`） |
| [`tools/a7r3_26k_craw_unpacker.py`](tools/a7r3_26k_craw_unpacker.py) | **`100+ fps` 原生 C 加速转换与巡检套件**：支持 `simulate`、`inspect` SD 卡扫描、`unpack` 及支持跨段 `.C01..C99` 断点续传与断电残段抢救的 `batch` 批量 `.cinemadng` 导出 |

### 二期核心工程蓝图（Pure-RAM cRAW、跨核桥、音画同步与真机 ABI 闭环）
| 报告路径 | 核心内容 |
| :--- | :--- |
| [`docs/06-R3-3.10-2.6K-cRAW-Pipeline-Blueprint.md`](docs/06-R3-3.10-2.6K-cRAW-Pipeline-Blueprint.md) | `IMX251` 全部 `SgcParam` 档位、`CamRdc` (`0xfc098000`)、`CamAif` `0xffff` 轮 3D 环形 DMA 与 4KB 容器对齐蓝图 |
| [`docs/07-R3-3.10-Linux-LIRO-IPC-Memory-Bridge.md`](docs/07-R3-3.10-Linux-LIRO-IPC-Memory-Bridge.md) | `/kmod/liro.ko` (`Linux ITRON`) 单内核 SMP 真身、全机物理内存表 (`PA = VMA - 0x60000000`) 与 `875.7 KiB` 预留空洞闭环 |
| [`docs/08-R3-3.10-Sequence-Movie-and-WAV-Sync-Closure.md`](docs/08-R3-3.10-Sequence-Movie-and-WAV-Sync-Closure.md) | `Sequence_Movie` 可写 `.got`、`DFECore::CamAif` 8 槽虚表、无锁零折断 SPSC 队列与 `48kHz .WAV` 同步录音闭环 |
| [`docs/09-R3-3.10-Target-HAL-ABI-and-Linker-Closure.md`](docs/09-R3-3.10-Target-HAL-ABI-and-Linker-Closure.md) | **真机全指令级安全复核、双域缓存行隔离、`libInfraFsys.so` (`/dev/mmca`) 零拷贝直写真身与主力机五步安全联调规程 (`PA 0x047EC000`)** |
| [`docs/10-R3-3.10-LIRO-Memory-Ownership-and-Cache-Audit.md`](docs/10-R3-3.10-LIRO-Memory-Ownership-and-Cache-Audit.md) | **静态内存归属（`ORIL`/`kemco.txt`/`Dmm`/`WBI` 生命周期与 `RWX` 权限边界）、三级缓存（L1/`PL310`/`I-cache`）、27 组 DMM 池与缺口证据总表** |
| [`docs/11-R3-3.10-Spare-Unit-Bringup-and-Fuse-Checklist.md`](docs/11-R3-3.10-Spare-Unit-Bringup-and-Fuse-Checklist.md) | **备用 `ILCE-7RM3 v3.10` 分阶段定量上机与硬熔断清单（冷拔电池恢复 -> 只读 `0x047EC000`/27 池 DMM -> Stage 2 空环回 -> `SPY_ONLY` 遥测 -> 单帧 `.CRW` 解包 -> 持续录制与 `INACT` 休眠）** |

### 一期底稿备查档案（BIONZ X 传统 10-bit 硬件终审全记录）
| 报告路径 | 核心内容 |
| :--- | :--- |
| [`docs/05-R3-3.10-Bonobo-DFE-and-RCCT-10bit-DCE.md`](docs/05-R3-3.10-Bonobo-DFE-and-RCCT-10bit-DCE.md) | `bonobo.bin` (H8S 防抖单片机) / `dfe_app.bin` 真身与全芯片 14 路 `RC`/`DST` 实时 10-bit 硬件缺失终审报告 |
| [`docs/04-R3-3.10-SyncYCOut-ISP-hardware.md`](docs/04-R3-3.10-SyncYCOut-ISP-hardware.md) | `SyncYCOut` 源头追踪与 BIONZ X ISP `DCE` 硬件能力初探 |
| [`docs/03-R3-3.10-0x1e-VBB-AVC-closure.md`](docs/03-R3-3.10-0x1e-VBB-AVC-closure.md) | 主核与 `Imola` 编码协处理器间 `0x1e` IPC 消息与 `VBB RX` 格式表解析 |
| [`docs/02-R3-3.10-10bit-patch-feasibility.md`](docs/02-R3-3.10-10bit-patch-feasibility.md) | `Imola` 编码通道参数审计与早期单点补丁不可行性评估 |
| [`docs/01-R3-3.10-REC-0x36-closure.md`](docs/01-R3-3.10-REC-0x36-closure.md) | `StdYcInfo +0x36` (`bit_depth`) 全局零写入追踪闭环 |

---

## 六、当前验证状态、联调招募与合规声明

### 当前验证边界
- **✅ 已完成验证（离线 / 仿真 / QEMU ARMv7 Linux）**：
  - 主机 C11 硬件在环测试 `Test 1..37`（含 ASan/UBSan/TSan 0 警告、27 池 DMM 分级/拼接、`SPY_ONLY` 只读遥测、硬件 `En/Run/FIFO` 停录 Fail-Closed 隔离与 PAL/NTSC 描述符全矩阵）；
  - 裸机 ARMv7 Thumb-2 编译审计及 `a7r3_liro_cave_v310.bin`（`46,841 B` / `48 KiB` RAM，`.data = 0`，`.bss = 0`） / `a7r3_craw_tab7_ram.so`（`73,076 B`，`117` 导出符号）与参考 `v3.10` 布局交叉核验；
  - 双进程 POSIX 共享内存 Stage 2 协议环回（`tests/stage2_shm_loopback.c`，7 项场景）、离线 `dlopen` Page 4 + `SPY_ONLY` 宿主安全退场验证（`tests/offline_tab7_host.c`）与 HIL `Test 21.2 / 36 / 37` 已在 **macOS 与 QEMU 32 位 ARMv7 Linux (`armv7l`, GCC 14.2.0)** 原生跑通；
  - 桌面端虚拟相机工作台与 SD 卡 `inspect` / 可断点续传 `batch` CinemaDNG 转换套件全链路自检。
- **⏳ 尚待备用机验证（主力机请继续只读）**：
  - 将 Linux 侧源码与菜单宿主（如单 `.so` 扩展菜单第 4 页，兼容已有第 1–3 页）合编集成；
  - 在同型号同固件 **备用 α7R III (`ILCE-7RM3 v3.10`)** 上验证恢复路径、核实 `LIRO` 物理内存归属与平台加载接口、真实硬件缓存维护、传感器 DMA 吞吐及长录时钟漂移。

诚邀拥有 **备用工程测试用 α7R III (`ILCE-7RM3 v3.10`)**、熟悉嵌入式 ARM Linux 底层调试与 `Astra` 平台的开发者参与合作或提交 Issue / PR！

**安全与开源合规声明**（完整条款见 **[DISCLAIMER.md](DISCLAIMER.md)**）：
1. **Clean-Room 原创代码（MIT License）**：本仓库仅包含独立撰写的硬件架构逆向文档、Clean-Room C11/Python 代码与仿真工具，**不包含任何索尼受版权保护的固件二进制、密钥或第三方非商业协议代码**。
2. **严守零刷机安全红线**：本仓库不提供任何绕过固件签名、Service Mode 越狱利用或进程注入脚本。切勿在日常主力相机上刷入任何非官方固件镜像或执行未验证的写入操作。
3. 开源许可详见 [LICENSE](LICENSE)。
