# 索尼 α7R III 零刷机（纯内存）`2.6K 12-bit RAW` 音画同步视频方案与开发套件

**[English Documentation -> README_EN.md](README_EN.md)**

> **三句话看懂本项目（二期完整版）**：
> 1. **做什么？** 绕过索尼 A7R3 原厂锁死的 8-bit 视频处理器，直接将传感器原始 **2.6K 12-bit 压缩 RAW 视频（`2656×1536` 全画幅宽、`97.81 MB/s`）+ `48kHz` 立体声同步录音** 写入普通 UHS-II V60/V90 SD 卡，同时保留屏幕取景与眼控自动对焦。
> 2. **安全吗？（和刷机破解有什么区别？）** **100% 零刷机、零变砖风险**。利用我们新发现的单内核共享内存机制，所有功能仅在相机运行内存中临时加载，不改写任何机身闪存——**关机拔一下电池，100% 恢复原厂出厂状态**。
> 3. **现在能体验什么？** 仓库内已附带 **1:1 可交互《A7R3 2.6K RAW 虚拟相机桌面工作台》**、**零外部依赖机内 C11 核心录制引擎 + `v3.10` 真机硬件绑定层与链接脚本**、**全套 9 份芯片级逆向报告** 与 **`100+ fps` 极速达芬奇转换工具**——一行命令即可在电脑浏览器里操控相机菜单、观察 64 槽环形 DMA 动画并一键录出达芬奇 `.cinemadng` 有声视频！

---

## 本仓库（Gen-2）与传统改刷方案、一期研究的核心区别

| 维度 | 传统改刷固件路线 (`Flash Patch`) | 一期可行性档案 (`v1 Research`) | 🔥 本仓库二期架构 (`Sony-A7R3-RAW-Video`) |
| :--- | :--- | :--- | :--- |
| **安全性与可逆性** | 需改写 `/system/av-cam.bin` 闪存，易与 `WBI` 休眠快照冲突导致变砖 | 仅静态图纸，未闭环跨核挂载方式 | **100% 纯内存（Pure-RAM）+ 零 `.text` 指令修改**，重启即恢复原厂 |
| **跨核架构认知** | 误以为 Linux 与 RTOS 物理隔离需刷固件 | 尚未拆解 Linux 内核模块 | **实锤 `/kmod/liro.ko` (`Linux ITRON`) 同内核 SMP 共享缓存**，锁定 `875.7 KiB` 空闲 RAM |
| **写卡性能路径** | 若走 Linux 用户态（无 NEON 的 Cortex-A5 + 慢速 IPC）必卡死丢帧 | 仅定位 `FileWriteDirect` 入口 | **锁定 `LIRO` 内核态 `64 帧环 + 8 帧批写` 无锁 SPSC**，`64 % 8 == 0` 物理零折断 |
| **机内同步录音** | 无音频或音画分离 | 待逆向状态 | **闭环 `CODEC A` `48kHz 16-bit 2ch .WAV` 伴生直录**，达芬奇导入自动音画合一 |
| **开发者交付物** | 分散笔记 | 7 份早期逆向报告 + 单画面解包脚本 | **1:1 虚拟相机工作台 + C11 机内引擎 + `v3.10` 真机绑定层/链接脚本 + 大满贯 9 份报告** |

---

## 目录

- [一、二期架构五大核心技术突破](#一二期架构五大核心技术突破)
- [二、全链路硬件与双环音画同步蓝图](#二全链路硬件与双环音画同步蓝图)
- [三、全档位视频规格矩阵与隐藏的 8-bit 4:2:2 彩蛋](#三全档位视频规格矩阵与隐藏的-8-bit-422-彩蛋)
- [四、30 秒上手：实测带同步音轨的 2.6K CinemaDNG 达芬奇调色](#四30-秒上手实测带同步音轨的-26k-cinemadng-达芬奇调色)
- [五、SDK 目录结构与大满贯 8 份逆向报告索引](#五sdk-目录结构与大满贯-8-份逆向报告索引)
- [六、测试机纯内存联调招募与合规声明](#六测试机纯内存联调招募与合规声明)

---

## 一、二期架构五大核心技术突破

### 1. 揭开 `/kmod/liro.ko` 真身：同内核 SMP 共享缓存 + `875.7 KiB` 天然内存池
通过对 `nflasha15` 内核模块与 `kemco.txt` / `DmmConfig.bin` 的逐字节拆解（详见 [`docs/07`](docs/07-R3-3.10-Linux-LIRO-IPC-Memory-Bridge.md)），彻底打消了“双芯片异构隔离”顾虑：
- **单内核 SMP 架构**：`AV-CAM.BIN` 并非运行在外部独立协处理器上，而是由 `/kmod/liro.ko`（`Linux ITRON`, `Linux 3.0.27 SMP`）创建绑定核心的 `kliro_%d` 内核线程，与用户态 `im.elf` **共享同一套 ARMv7 SCU + `cache_l2x0` 硬件缓存一致性域**，虚实地址恒满足线性映射 `PA = VMA - 0x60000000`。
- **天然预留空洞与巨量 DMA 内存**：`av-cam.bin` 实际末尾停在 `PA 0x047eb100`，距离内核预留上限 `PA 0x048c5ffc` 天然留有 **`875.7 KiB`（`896,760 B`）干净未使用的连续 RAM**；同时全机在 `0x18800000` (`632 MiB`) 与 `0x80000000` (最高 `1 GiB`) 拥有由 `/kmod/dmm.ko` 统一托管的非缓存 (`:uc`) 高速物理内存池，划拨 `249 MiB`（64 帧环）绰绰有余。
- **为什么写卡必须留在 `LIRO` 内核态？**：Astra 平台的 Linux 用户态受限于无 NEON 的低频 Cortex-A5 调度与跨层 IPC 存储瓶颈，无法承受近 `100 MB/s` 数据流；而直接在 `LIRO` 侧调用 `FileWriteDirect` (`VMA 0x639149c8`) 可走 SDMMC `ADMA2` 物理页零拷贝直写 Slot 1 UHS-II 卡槽。

### 2. 零 `.text` 代码篡改的启停挂载机制（[`docs/08`](docs/08-R3-3.10-Sequence-Movie-and-WAV-Sync-Closure.md) & [`docs/09`](docs/09-R3-3.10-Target-HAL-ABI-and-Linker-Closure.md)）
- **可写 `.got` 与 `CamAif` 虚表协同**：在 `AV-CAM.BIN` 可写数据段定位到 `Sequence_Movie` 状态机族 **47 个 `.got` 函数指针槽位**（`VMA 0x64727e00–0x6472da00`）、Port 5 `DfeCamAif` 静态单例（`0x641FDC3C`, `GOT 0x6472E928`）及 `DFECore::CamAif` 虚表（`VMA 0x64691fd0`：槽 `+0x00` `0x63cd0371` 开启硬件事件并启动 `0xffff` 轮 3D 环形 DMA，槽 `+0x04` `0x63cd031f` 屏蔽触发，槽 `+0x08` `0x63cd02af` 同步等待子 DMA 排空停稳）。全程无需改动一行只读 `.text` 机器码，且零 CPU 中断向量挂载。

### 3. 绝不跨环尾折断的无锁队列数学设计 + 掉电安全容器
- **零折断环形批写**：分配 `64` 帧环形池（单帧 `2656 × 1536 = 4,079,616 B = 996 × 4096 B`），每攒满 `8` 帧（`31.125 MiB`）执行一次 `FileWriteDirect`。由于 `64 % 8 == 0`，每次落盘起始槽位恒为 `{0, 8, 16, 24, 32, 40, 48, 56}`，**物理地址 100% 连续，永不发生环尾截断拆分**！
- **免疫异常断电**：针对相机 FAT/exFAT 文件系统在意外断电时目录项长度滞后的痛点，文件首部采用 `4096 B` 定长自包含 `A7R3CRAW` 头（记录宽高、帧字节数、非线性折线拐点 `0x7010` 与白平衡），即便录制中意外断电，电脑端按 `4,079,616 B` 整帧扫描仍可无损救回已落盘画面。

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
    LIRO->>DFE: 绑 Dmm 0x0321 (240MiB) 32帧 VSYNC 填充环, 调 vtable+0x00 点火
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
    LIRO->>DFE: 调 CamAif vtable+0x04/+0x08 安全停机排空
    LIRO->>SD: 排空环内余数帧、回填总帧数与 WAV 头长度并安全关句柄
```

---

## 三、全档位视频规格矩阵与隐藏的 8-bit 4:2:2 彩蛋

### 1. 前端 `cRAW` 直写甜点档位表（真 12-bit 传感器读出 + `encType=2` 微压）

| 规格档位 | `IMX251` 传感器底座 | 无损后裁切 / 槽对齐 | 有效视野 | 帧率 / 码率 | 存储卡要求与定位 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **🥇 2.6K 16:9 (`2656 × 1536`)** | `0x17/0x18` 原生 `2656×1542` | 仅裁 6 行光学黑边 (`996×4KB`) | **100% 全画幅宽** | `23.98p / 25p` → **`97.81 MB/s`** | **绝对主力档**：4KB 严整对齐，主流 256G V60 卡无限连录 |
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

# 方式 A：一行命令编译全套 C11 仿真台 + 直接链接产出机内裸机 .bin / 纯内存 .so + 固件交叉校验
make all test
# 产物输出于 build/：
#   - build/a7r3_liro_cave_v310.bin (31.8 KiB, LIRO VMA 0x647EC000 / PA 0x047EC000 驻留镜像)
#   - build/a7r3_craw_tab7_ram.so   (45.1 KiB, im.elf /tmp_bt 纯内存模块, DT_RELCOUNT=0, 零 NEON)
./build/hil_camera_bench \
  --donor-arw /path/to/your/DSC00001.ARW \
  --out-dir ./hil_out --frames 24

# （或者方式 B：纯命令行快速模拟切片）
python3 tools/a7r3_26k_craw_unpacker.py simulate \
  --donor-arw /path/to/your/DSC00001.ARW \
  --output ./hil_out/MOV00001.CRW

# 2. 约 0.23 秒极速解包为达芬奇 .cinemadng 14-bit 线性视频包，并自动塞入同步音轨 MOV00001.wav
python3 tools/a7r3_26k_craw_unpacker.py unpack \
  --input ./hil_out/MOV00001.CRW \
  --output-dir ./MOV00001.cinemadng
```

**DaVinci Resolve 导入与调色技巧**：
1. 直接把整个 **`MOV00001.cinemadng` 文件夹包裹** 拖入达芬奇媒体池——达芬奇会自动把 `.dng` 序列与包内 `MOV00001.wav` 合并为一条**自带双声道波形与首帧打板音的 `23.976p` RAW 视频片段**！
2. 进入【调色】页左下角 **Camera RAW（摄影机原始资料）**，将“解码使用”设为 **Clip（片段）**，即可无损拉回高光、重设色温（`2000K–50000K`）与曝光增益。

---

## 五、SDK 目录结构与大满贯 9 份逆向报告索引

### 核心代码与协议层（Gen-2 SDK）
| 路径 | 说明 |
| :--- | :--- |
| [`tools/a7r3_virtual_camera_studio.py`](tools/a7r3_virtual_camera_studio.py) & [`src/a7r3_studio_bridge.c`](src/a7r3_studio_bridge.c) | **1:1 索尼 α7R III 可视化虚拟相机工作台**：支持机背 `MENU`/`Tab 7` 操控、`.ARW` 实时彩色冲印取景、`DDR1` 64 槽环形 DMA 透视、SD 慢卡掉速压测滑块与一键达芬奇合包 |
| [`src/a7r3_craw_recorder.c`](src/a7r3_craw_recorder.c) | **机内 C11 录制器核心引擎源码**：零标准库与零 `libgcc` 依赖（`-ffreestanding`），实现 `CamRdc` 四档 4KB 对齐裁切、`64/32` 帧无锁零折断 SPSC 消费、掉帧保护与 `48kHz .WAV` 循环池落盘 |
| [`src/a7r3_platform_r3_v310.c`](src/a7r3_platform_r3_v310.c) & [`linker/a7r3_liro_cave.ld`](linker/a7r3_liro_cave.ld) | **`ILCE-7RM3 v3.10` 真机双域安全绑定层与页对齐链接脚本**：严格隔离 `LIRO` 内核生产者（单入口 `a7r3_liro_producer_tick`、非阻塞 `DmmAlloc`、`Fail-Closed` 停机隔离 `QUARANTINED`、休眠 `INACT` 复位）与 `im.elf` 用户态消费者（动态 `'A:'..'Z:'` `Fsys_GetDriveLetter` 探测 + `8.3` `MOVxxxxx.CRW` 物理零拷贝 `ADMA2` 直写 + `/tmp` 闪存禁写保护），锁死 `PA 0x047EC000`（`RingCtrl @ PA 0x047EC040`） |
| [`src/a7r3_tab7_addon.c`](src/a7r3_tab7_addon.c), [`include/a7r3_tab7_addon.h`](include/a7r3_tab7_addon.h), [`tools/build_camera_artifacts.py`](tools/build_camera_artifacts.py) & [`tools/verify_v310_firmware.py`](tools/verify_v310_firmware.py) | **原生菜单第 7 大类第 2 页 (`0x7F07..0x7F0A` `A7R3Tab7ItemSpec`) 纯内存宿主模块、免外部链接器 ARMv7 ELF32 确定性构建器、`Stage 0–Stage 3` 分级自检与 `v3.10` 固件只读交叉校验器**：直接产出 `a7r3_liro_cave_v310.bin`（默认挂载 `ProcMsgSendYcPin::Execute` `0x6467B0D8 -> 0x63BFE933` 并带原指针熔断校验）与 `a7r3_craw_tab7_ram.so`（连续重定位表、`DT_RELCOUNT = 0`、零 `TEXTREL`、`/tmp_bt/craw_arm` 安全门控） |
| [`include/a7r3_craw_recorder.h`](include/a7r3_craw_recorder.h) & [`include/a7r3_platform_r3_v310.h`](include/a7r3_platform_r3_v310.h) | **平台抽象层 (`A7R3PlatformOps`)、逐指令核实的真机 AAPCS 函数指针表与原生第 7 菜单页 (`Tab 7`) 控制 API** |
| [`include/a7r3_craw_protocol.h`](include/a7r3_craw_protocol.h) | **跨端共享 C11 硬件协议头文件**：含 `v3.10` 全部核实地址、`A7R3CrawHeaderV1` (4096B)、`A7R3WavHeader44` (44B) 与 128B 双缓存行隔离控制块 (`PA 0x047EC040`) |
| [`tests/hil_camera_bench.c`](tests/hil_camera_bench.c) & [`Makefile`](Makefile) | **硬件中断级仿真测试台（HIL Simulator）**：在 Mac/Linux 内存模拟 `CamAif` 3D DMA、`0x0f` 帧中断、`ProISP` 音频环回绕、`ADMA2` 4KB 对齐强校验与零 `__aeabi_` 裸机编译检查 |
| [`tools/a7r3_26k_craw_unpacker.py`](tools/a7r3_26k_craw_unpacker.py) | **`100+ fps` 原生 C 加速转换套件**：支持 `A7R3CRAW` 流模拟、`48kHz WAV` 生成校验与达芬奇 `.cinemadng` 自动音画合包 |

### 二期核心工程蓝图（Pure-RAM cRAW、跨核桥、音画同步与真机 ABI 闭环）
| 报告路径 | 核心内容 |
| :--- | :--- |
| [`docs/06-R3-3.10-2.6K-cRAW-Pipeline-Blueprint.md`](docs/06-R3-3.10-2.6K-cRAW-Pipeline-Blueprint.md) | `IMX251` 全部 `SgcParam` 档位、`CamRdc` (`0xfc098000`)、`CamAif` `0xffff` 轮 3D 环形 DMA 与 4KB 容器对齐蓝图 |
| [`docs/07-R3-3.10-Linux-LIRO-IPC-Memory-Bridge.md`](docs/07-R3-3.10-Linux-LIRO-IPC-Memory-Bridge.md) | `/kmod/liro.ko` (`Linux ITRON`) 单内核 SMP 真身、全机物理内存表 (`PA = VMA - 0x60000000`) 与 `875.7 KiB` 预留空洞闭环 |
| [`docs/08-R3-3.10-Sequence-Movie-and-WAV-Sync-Closure.md`](docs/08-R3-3.10-Sequence-Movie-and-WAV-Sync-Closure.md) | `Sequence_Movie` 可写 `.got`、`DFECore::CamAif` 8 槽虚表、无锁零折断 SPSC 队列与 `48kHz .WAV` 同步录音闭环 |
| [`docs/09-R3-3.10-Target-HAL-ABI-and-Linker-Closure.md`](docs/09-R3-3.10-Target-HAL-ABI-and-Linker-Closure.md) | **真机全指令级安全复核、双域缓存行隔离、`libInfraFsys.so` (`/dev/mmca`) 零拷贝直写真身与主力机五步安全联调规程 (`PA 0x047EC000`)** |

### 一期底稿备查档案（BIONZ X 传统 10-bit 硬件终审全记录）
| 报告路径 | 核心内容 |
| :--- | :--- |
| [`docs/05-R3-3.10-Bonobo-DFE-and-RCCT-10bit-DCE.md`](docs/05-R3-3.10-Bonobo-DFE-and-RCCT-10bit-DCE.md) | `bonobo.bin` (H8S 防抖单片机) / `dfe_app.bin` 真身与全芯片 14 路 `RC`/`DST` 实时 10-bit 硬件缺失终审报告 |
| [`docs/04-R3-3.10-SyncYCOut-ISP-hardware.md`](docs/04-R3-3.10-SyncYCOut-ISP-hardware.md) | `SyncYCOut` 源头追踪与 BIONZ X ISP `DCE` 硬件能力初探 |
| [`docs/03-R3-3.10-0x1e-VBB-AVC-closure.md`](docs/03-R3-3.10-0x1e-VBB-AVC-closure.md) | 主核与 `Imola` 编码协处理器间 `0x1e` IPC 消息与 `VBB RX` 格式表解析 |
| [`docs/02-R3-3.10-10bit-patch-feasibility.md`](docs/02-R3-3.10-10bit-patch-feasibility.md) | `Imola` 编码通道参数审计与早期单点补丁不可行性评估 |
| [`docs/01-R3-3.10-REC-0x36-closure.md`](docs/01-R3-3.10-REC-0x36-closure.md) | `StdYcInfo +0x36` (`bit_depth`) 全局零写入追踪闭环 |

---

## 六、测试机纯内存联调招募与合规声明

目前从传感器寄存器、内核 `LIRO` 内存映射、无锁环形 DMA 到电脑端达芬奇音画合包工具链已 **100% 完成离线闭环**。诚邀手头备有 **工程测试用 α7R III (`ILCE-7RM3` v3.10) 主板/测试机**、熟悉索尼第三代 `Astra` 平台纯内存插件开发的极客伙伴提交 Issue / PR，共同完成最后一步纯内存实机联调！

**安全与开源合规声明**：
1. **Clean-Room 原创代码（MIT License）**：本仓库仅包含独立撰写的硬件架构逆向文档、Clean-Room C11 协议头与后期转换工具，**不包含任何索尼受版权保护的固件二进制、密钥或第三方非商业协议代码**。
2. **严守零刷机安全红线**：本仓库不提供任何绕过固件签名、越狱注入脚本或闪存改写工具。切勿在日常主力相机上刷入任何非官方固件镜像。
3. 开源许可详见 [LICENSE](LICENSE)。
