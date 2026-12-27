# STM32F407 Pure FC/NES Handheld Console (`nes_stm32f407`)

基于 **正点原子探索者 `STM32F407ZGT6`** 开发板的纯裸机高性能 **FC/NES 游戏机**独立工程（针对 **4.3 寸 `NT35510 (0x5510)` `800×480` 电容屏**深度优化，同时自适应兼容 `SSD1963`、`ILI9806`、`ST7796` 等屏幕）。

---

## 核心特性

- **纯裸机零冗余架构**：彻底剥离 RTOS（uC/OS-II）、网络栈与无关外设库，Flash 占用仅 **~136 KB**，外部 **1MB FSMC SRAM（963 KB 可用池）100% 独占分配给 NES 模拟器**。
- **`800×480` 横屏掌机布局（2× 整数倍无损点对点显示）**：
  - **中央画面区（`512×480`）**：完整 `256×240` 原生画面 2× 整数倍放大，零画面裁剪、纵向 100% 满屏，片内 SRAM 预查表 + FSMC 突发直推 `LCD->LCD_RAM`。
  - **双侧多点触控手柄区（左右各 `144×480`）**：包含 **8 向滑动十字方向键**（支持《魂斗罗》斜向瞄准）、直径 `74px` 实心圆形 **`(A)` / `(B)`** 街机按键、**15Hz 连发 `[TA]` / `[TB]`**、**`[A+B]` 组合键**、**`[SELECT]` / `[START]`**、**`[VOL]` 实时音量**与 **`[EXIT]` 退出**按钮，支持局部差分按下高亮反馈。
- **60Hz 零阻塞 5 点电容多点触控扫描**：
  - 兼容全批次 `5510` 屏幕 Goodix 触控芯片（`GT9147` / `GT911` / `GT1151` / `GT917S` / `GT9271`）及 `FT5206`。
  - 采用单次连续 I2C Burst 连读（双指扫描仅 `~0.42 ms`），消除原厂驱动 10 帧节流（166ms 延迟）与阻塞延时。
- **硬件级 60Hz 音画同步**：
  - `ES8388 + I2S2 PLLI2S (22050 Hz)` 双缓冲 DMA 中断 + `__WFI()` 亚微秒级帧同步，60Hz 游戏逻辑零抖动、音频零破音。
- **Cortex-M4 Thumb-2 汇编 6502 CPU 引擎 + 修复版 NES 核心**：
  - 修复 PPU `$2007` 延迟读缓冲、Sprite 0 透明像素碰撞误判、APU 内存泄漏、Mapper 73 16 位 IRQ 计数器截断等多项模拟精度问题，支持 44+ 种常见 Mapper（Mapper 0/1/2/3/4 等）。
- **多输入源并存 + 免 SD 卡内置自检 ROM**：
  - **电容屏虚拟手柄**、**USB 游戏手柄**、**USB 键盘（双人同屏 + 连发）**与**板载实体按键 / TPAD** 无需切换即可同时使用。
  - 内置 24KB 6502 交互式音视频/手柄自检 ROM，不插 TF 卡即可一键验证整机音画与多点触控。

---

## 目录结构

```text
├── Drivers/
│   ├── CMSIS/              # STM32F407xx CMSIS 头文件与裸机 8KB 主栈启动文件
│   ├── SYSTEM/             # 168MHz 时钟、SysTick 延时、USART1 串口日志
│   └── BSP/                # 精简板级驱动 (LCD/5510, TOUCH/GT9xxx, SRAM, SDIO, I2S, ES8388, SPI, NORFLASH, KEY, TPAD)
├── Middlewares/
│   ├── NES/                # 跨平台修复版 NES 核心 (PPU/APU/44+ Mappers + Cortex-M4 6502 汇编/纯C双后端)
│   ├── USB/                # 裸机精简版 USB OTG_FS Host HID (支持 USB 游戏手柄与双人 USB 键盘)
│   ├── FATFS/              # 裸机 FatFs (支持 PRIMASK 嵌套临界区保护 SDIO 轮询 FIFO)
│   ├── MALLOC/             # 三区内存管理 (SRAMIN 100KB + SRAMCCM 60KB + SRAMEX 963KB)
│   └── TEXT/               # 可选 W25Q128 GBK 中文字库支持 (缺失时自动降级纯英文 UI)
├── Projects/MDK-ARM/
│   └── atk_f407_nes.uvprojx # Keil MDK-ARM v5 (ARMCC V5.06) 工程文件
├── Output/
│   └── atk_f407_nes.hex    # 可直接烧录的预编译固件
└── User/
    ├── main.c              # 硬件自检与横屏初始化入口
    ├── nes_console_ui.c    # 800x480 全触控游戏大厅与内置 6502 自检 ROM
    └── nes_port_stm32f407.c # FSMC 显示、60Hz 多点触控虚拟手柄、ES8388 I2S DMA 与输入融合层
```

---

## 快速上手

1. **编译或直接烧录**：
   - 使用 Keil MDK-ARM v5 打开 `Projects/MDK-ARM/atk_f407_nes.uvprojx` 编译下载，或直接烧录 `Output/atk_f407_nes.hex`。
2. **双盘读取、交互式文件浏览对话框与板载 SPI Flash 一键拷入（`0:` TF/SD 卡 + `1:` 板载 `W25Q128` SPI Flash）**：
   - 点击大厅左下角 **`[浏览 / BROWSE]`**（或按手柄 `B` 键）可打开**交互式文件夹浏览对话框**，支持在 `0:/`（SD 卡）与 `1:/`（板载 SPI Flash）任意层级子文件夹中逐级进出目录查找 `.nes` 文件，直接点选运行或一键拷入板载 Flash。
   - 大厅首页同时自动递归扫描双盘游戏，以青色 `[FLS]` 与绿色 `[SD]` 标签区分，点击顶部状态栏可切换 `[全部 / 仅Flash / 仅SD卡]` 视图。
   - 选中 SD 卡上的游戏后点击 **`[拷入FLS / TO-FLS]`** 即可一键写入板载 SPI Flash（`1:/NES/`），拔掉 TF 卡也可脱机畅玩（未插卡也可点击 **`[自检 / DEMO]`** 运行内置测试 ROM）。
3. **操控说明**：
   - **电容触屏**：全程支持大厅点选翻页/音量调节，以及游戏内左右双侧多点触控虚拟手柄。
   - **USB 手柄 / 键盘**：接入开发板 `USB_HOST` 接口即插即用（键盘 1P：`W/S/A/D` + `K(A)/J(B)` + `I/U(连发)` + `Space/Enter`；2P：`方向键` + 小键盘 `3/2/6/5`）。
   - **板载按键**：`KEY0=A`、`KEY2=B`、`KEY1=Start`；短按 `WK_UP` 调节音量，长按 `WK_UP` 或轻触 `TPAD`（或点击屏幕左上角 `[EXIT]`）返回游戏大厅。
