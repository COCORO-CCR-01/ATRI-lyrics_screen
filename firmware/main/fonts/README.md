# lyrics fonts -- ESP32-P4 + LVGL 9.6 点阵字库

歌词屏用的 2 bpp 点阵字库：横屏歌词原文 40 px，译文/设置界面 24 px。
字符集覆盖 简体中文（GB2312 一二级）、日文（JIS X 0208 一二水准 + 假名）与 ASCII，
两套字体字符集完全相同。

## 1. 产物与体积

| 文件 | 字号 | bpp | glyph 数 | `.c` 文本字节 | 编译后 `.rodata` | 生成耗时 |
|---|---|---|---|---|---|---|
| `lyrics_font_40.c` | 40 px | 2 | 10460 | 24567967 | 4058560 B (3.87 MB) | 2.0 s |
| `lyrics_font_24.c` | 24 px | 2 | 10460 | 10002959 | 1611832 B (1.54 MB) | 1.4 s |

- `.c` 文本字节：源文件大小（十六进制 `0xXX,` 文本形式，约为二进制数据的 6 倍）。
- 编译后 `.rodata`：**真正占用 flash 的体积**，由 `riscv32-esp-elf-gcc -c` + `riscv32-esp-elf-size -A` 实测。
- 两套字体 `.rodata` 合计 **5.41 MB**（5670392 字节），低于 6 MB 预算，
  因此 **没有裁剪字符集**，保留 GB2312 一级+二级 + JIS 第一/二水准 + 假名 + ASCII 全量。
- 字体结构体：`lyrics_font_40`（line_height 51 / base_line 11）、
  `lyrics_font_24`（line_height 31 / base_line 7），均为 `const lv_font_t`
  （LVGL 9 要求 const，`LV_FONT_DECLARE` 可直接引用）。
- 每个 `.c` 只 `#include "lvgl.h"`（已把 lv_font_conv 生成的双分支 include 归一化），
  UTF-8 无 BOM、LF 换行。

## 2. 源字体

| 角色 | 文件 | face | 字体 | upem |
|---|---|---|---|---|
| 主字体（几乎所有字形） | `C:\Windows\Fonts\msyh.ttc` | 0 | Microsoft YaHei Regular | 2048 |
| 补充字形 | `C:\Windows\Fonts\YuGothR.ttc` | 0 | Yu Gothic Regular | 2048 |

- 两个 TTC 都用 `fontTools.ttLib.TTCollection` 导出 face 0 为独立 TTF。
- 微软雅黑覆盖字符集的绝大部分，缺 **18 个**数学/音乐符号
  （Å⇒⇔∀∃∇∋∬≪≫⊂⊃⊆⊇◯♪♭♯），这些字形从 Yu Gothic 复制轮廓合并进雅黑：
  两个字体 upem 都是 2048、基线一致，直接拷贝轮廓不需要缩放，
  最终只有 **一个源 TTF、一套垂直度量**，不会出现中英日基线错位。
- 合并时删除了 `hdmx/VDMX/LTSH`（Windows hinting 缓存）与
  `vmtx/vhea/VORG`（竖排度量），并把 `post` 降为 format 3.0、
  重算 `maxp.numGlyphs` —— 这些表在追加字形后会失效，LVGL 也用不到。

### 取舍（重要）

- **日文汉字用的是简体中文字形**（雅黑），不是日式字形（如「直」「骨」「込」「今」的细微差别）。
  歌词屏可读性无影响；若必须严格日式字形，需要把 JIS 那部分改用 Yu Gothic 单独出一套字体。
- 雅黑缺少的 `♪ ♯ ♭ ◯ ∀ ∃ ∈ ∇ …` 来自 Yu Gothic，字形风格略细，但与雅黑同基线、同 em。

## 3. 字符集

| 分组 | 字符数 |
|---|---|
| ASCII 0x20-0x7E | 95 |
| CJK punctuation 0x3000-0x303F | 64 |
| Hiragana 0x3040-0x309F | 96 |
| Katakana 0x30A0-0x30FF | 96 |
| GB2312 level 1 | 3755 |
| GB2312 level 2 | 3008 |
| JIS X 0208 level 1 | 3059 |
| JIS X 0208 level 2 | 3820 |
| union (after de-dup) | 10463 |
| dropped (unassigned code points) | 3 |
| final | 10460 |

构造规则（`generate_fonts.py` 里实现）：

- ASCII `0x20-0x7E`
- 中文标点/全角 `0x3000-0x303F`
- 平假名 `0x3040-0x309F`、片假名 `0x30A0-0x30FF`
- 常用简体汉字：GB2312 一级 + 二级，Python 枚举双字节 `0xB0A1-0xF7FE` 用 `gb2312` 解码
- 常用日文汉字：JIS X 0208 第 1/2 水准，`shift_jis` 解码 `0x8140-0x9FFC` 与 `0xE040-0xEAA4`
- 两边取并集去重；丢弃 Unicode 未分配码位（`unicodedata.category == 'Cn'`，
  实际只丢了 3 个：U+3040、U+3097、U+3098，来自平假名区间的空洞）
- 最终 **10460 个字符**，`charset.txt` 里逐字记录

## 4. 生成参数

```text
lv_font_conv --font <subset.ttf> -r 0x0-0x10FFFF --size 40 --bpp 2 \
             --no-kerning --no-compress --format lvgl \
             --lv-font-name lyrics_font_40 -o lyrics_font_40.c
```

- `--bpp 2`：4 级灰度。40 px 汉字平均 38x38 像素，2 bpp 足够平滑，体积约为 4 bpp 的一半。
- `--no-compress`：不启用 RLE，字模可直接从 memory-mapped flash / PSRAM 读，
  省 RAM、省解码 CPU；代价是体积比压缩版大约 1.6~2 倍。
- `--no-kerning`：中日文混排用不到 kerning，去掉省掉整张 `kern_dsc`。
- 源字体先用 fontTools `subset` 裁到目标字符集，再让 lv_font_conv 用 `-r 0x0-0x10FFFF`
  全量扫描，避免把上万字符塞进命令行（Windows 32 KB 命令行限制 + 引号转义问题）。
- 生成 77 段 cmap range（lv_font_conv 按码位间隙切分），查找时最多比较 77 次，可忽略。

## 5. 集成要求（必读）

1. **必须打开 `LV_FONT_FMT_TXT_LARGE = 1`**。字模位图 3.9 MB > 1 MB（`bitmap_index` 默认只有 20 bit），
   lv_font_conv 已在 `.c` 末尾加了 `#error` 守卫；`fonts.h` 也加了同样的检查。

   ESP-IDF 的 `sdkconfig.defaults` 里加一行：

   ```text
   CONFIG_LV_FONT_FMT_TXT_LARGE=y
   ```

   或 `idf.py menuconfig` -> `Component config` -> `LVGL` -> `Font` -> `Enable large fonts`。
   打开后 `lv_font_fmt_txt_glyph_dsc_t` 从 8 字节变 12 字节，
   10461 个 glyph 的 `glyph_dsc` 约 122 KB（已算在上表 `.rodata` 里）。

2. 编译 `lyrics_font_40.c` / `lyrics_font_24.c` 时，包含路径要有 LVGL 根目录
   （`lvgl.h` 就在根目录下）。ESP-IDF 的 lvgl 组件默认已把根目录放进 `INCLUDE_DIRS`。
   若构建系统使用 `LV_CONF_INCLUDE_SIMPLE`，`lv_conf.h` 也需在包含路径上（本仓库用 Kconfig 生成，无需手写）。

3. 字模放在 `.rodata`（flash），运行时 `lv_font_t` 直接指向 flash，不需要额外 RAM；
   前提是 flash 走 memory-mapped 读（ESP32-P4 默认如此）。若把 `.rodata` 放到 PSRAM 也可，
   但要注意 PSRAM 的 cache 配置。

## 6. 用法

```c
#include "fonts.h"

/* 横屏歌词原文 */
lv_obj_set_style_text_font(label_lyric, &lyrics_font_40, LV_PART_MAIN);
/* 译文 / 设置界面 */
lv_obj_set_style_text_font(label_trans, &lyrics_font_24, LV_PART_MAIN);
```

作为整屏默认字体：

```c
lv_obj_set_style_text_font(lv_screen_active(), &lyrics_font_40, LV_PART_MAIN);
```

## 7. 重建

依赖（本机已装）：

```powershell
python -m pip install fonttools
npm i -g lv_font_conv
```

在本目录执行：

```powershell
python generate_fonts.py                       # 全量字符集，40px + 24px
python generate_fonts.py --sizes 40            # 只重建 40px
python generate_fonts.py --charset lite        # 空间紧张：GB2312 一级 + JIS 第一水准 + 假名 + ASCII
python generate_fonts.py --no-verify           # 跳过 gcc 自检
python generate_fonts.py --lvgl <LVGL根目录>   # 换 LVGL 路径
```

脚本会：从系统字体提取 TTF -> 合并补字 -> subset -> 调 `lv_font_conv` -> 归一化 include
-> 写 `fonts.h` / `README.md` / `charset.txt` / `font_stats.json` -> 用 RISC-V gcc 自检。
中间文件放在 `%TEMP%\lyrics_fontgen`（`--workdir` 可改），不会污染本目录。

`--charset lite`：ASCII + 标点 + 假名 + GB2312 一级 + JIS 第一水准，共 5420 个字符，
实测 `.rodata` 40px 2.01 MB / 24px 0.80 MB（本机实测值），是体积吃紧时的降级方案
（代价：GB2312 二级字、JIS 第二水准字会缺字，屏幕上显示为空白/方块）。

## 8. 自检结果

```powershell
$gcc  = "D:\ProgramFiles\Espressif\tools\tools\riscv32-esp-elf\esp-14.2.0_20260121\riscv32-esp-elf\bin\riscv32-esp-elf-gcc.exe"
$lvgl = "C:\Users\Atri\Desktop\lyrics\esp32p4-lvgl-hello\managed_components\lvgl__lvgl"
& $gcc -fsyntax-only -std=gnu17 -DLV_CONF_SKIP -DLV_FONT_FMT_TXT_LARGE=1 -I"$lvgl" -I"$lvgl\include" lyrics_font_40.c
& $gcc -fsyntax-only -std=gnu17 -DLV_CONF_SKIP -DLV_FONT_FMT_TXT_LARGE=1 -I"$lvgl" -I"$lvgl\include" lyrics_font_24.c
```

| 文件 | `-fsyntax-only` | 耗时 | 目标文件 | `.rodata` |
|---|---|---|---|---|
| `lyrics_font_40.c` | OK | 3.9 s | 4062500 B | 4058560 B |
| `lyrics_font_24.c` | OK | 2.5 s | 1615772 B | 1611832 B |

生成时间：2026-12-11 23:00:09；工具链：lv_font_conv 1.5.3 / LVGL 9.6 / Python 3.15
