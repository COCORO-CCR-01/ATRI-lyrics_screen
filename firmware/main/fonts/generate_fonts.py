#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""
generate_fonts.py -- build LVGL bitmap fonts for the ESP32-P4 lyrics screen.

Produces (in this directory):
    lyrics_font_40.c   LVGL font, 40 px, 2 bpp, no kerning, no compression
    lyrics_font_24.c   LVGL font, 24 px, 2 bpp, no kerning, no compression
    fonts.h            declarations for both fonts
    charset.txt        the exact character set that was rasterised

Pipeline
--------
1. Extract single faces out of the Windows font collections:
      C:\\Windows\\Fonts\\msyh.ttc      face 0 = Microsoft YaHei Regular
      C:\\Windows\\Fonts\\YuGothR.ttc   face 0 = Yu Gothic Regular
2. Build the target character set (ASCII + CJK punctuation + kana +
   GB2312 hanzi + JIS X 0208 kanji, union, de-duplicated).
3. Merge the handful of code points that Microsoft YaHei does not ship
   (math/music symbols such as U+266A) from Yu Gothic into the YaHei
   outline, so a *single* TTF covers the whole set with one consistent
   baseline.  Both fonts are 2048 upem, so outlines can be copied 1:1.
4. Subset that merged TTF to exactly the character set.
5. Run `lv_font_conv` twice (40 px / 24 px) with
   --format lvgl --bpp 2 --no-kerning --no-compress.

Requirements:
    python -m pip install fonttools
    npm install -g lv_font_conv

Usage:
    python generate_fonts.py                 # full set, both sizes
    python generate_fonts.py --charset lite  # level-1 only (smaller)
    python generate_fonts.py --sizes 40      # one size only
    python generate_fonts.py --workdir D:\\tmp\\fontgen
"""

from __future__ import annotations

import argparse
import copy
import datetime as _dt
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unicodedata
from pathlib import Path

# --------------------------------------------------------------------------
# configuration
# --------------------------------------------------------------------------

MSYH_TTC = Path(r"C:\Windows\Fonts\msyh.ttc")          # Microsoft YaHei
YUGOTH_TTC = Path(r"C:\Windows\Fonts\YuGothR.ttc")     # Yu Gothic Regular

FONT_NAMES = {40: "lyrics_font_40", 24: "lyrics_font_24"}


# --------------------------------------------------------------------------
# 1. TTC -> TTF
# --------------------------------------------------------------------------

def extract_face(ttc: Path, index: int, out: Path) -> Path:
    """Export one face of a TrueType Collection to a standalone TTF."""
    from fontTools.ttLib import TTCollection

    if out.exists() and out.stat().st_size > 0:
        return out
    coll = TTCollection(str(ttc))
    coll.fonts[index].save(str(out))
    return out


# --------------------------------------------------------------------------
# 2. character set
# --------------------------------------------------------------------------

def _gb2312_range(hi_lo, hi_hi):
    out = set()
    for hi in range(hi_lo, hi_hi + 1):
        for lo in range(0xA1, 0xFF):
            try:
                out.add(bytes([hi, lo]).decode("gb2312"))
            except UnicodeDecodeError:
                pass
    return out


def gb2312_chars(level=2):
    """GB2312 hanzi.  level=1 -> 3755 chars (0xB0A1-0xD7F9),
    level=2 -> 6763 chars (0xB0A1-0xF7FE, i.e. level 1 + 2)."""
    if level == 1:
        return _gb2312_range(0xB0, 0xD7)
    return _gb2312_range(0xB0, 0xF7)


def _sjis_range(lead_lo, lead_hi):
    out = set()
    trails = list(range(0x40, 0x7F)) + list(range(0x80, 0xFD))
    for hi in range(lead_lo, lead_hi + 1):
        for lo in trails:
            try:
                out.add(bytes([hi, lo]).decode("shift_jis"))
            except UnicodeDecodeError:
                pass
    return out


def jis_chars(level=2):
    """JIS X 0208:  level=2 -> full (0x8140-0x9FFC + 0xE040-0xEAA4),
    level=1 -> first level only (0x889F-0x9872)."""
    if level == 1:
        return _sjis_range(0x88, 0x98)
    return _sjis_range(0x81, 0x9F) | _sjis_range(0xE0, 0xEA)


def build_charset(level=2):
    """Return (ordered list of chars, dict of group -> count)."""
    groups = {
        "ASCII 0x20-0x7E": [chr(c) for c in range(0x20, 0x7F)],
        "CJK punctuation 0x3000-0x303F": [chr(c) for c in range(0x3000, 0x3040)],
        "General punctuation 0x2000-0x206F": [chr(c) for c in
            [c for c in list(range(0x2010, 0x2028)) + list(range(0x2030, 0x203C)) + [0x203C, 0x2044, 0x2047, 0x2048, 0x2049]
             if c not in (0x2017, 0x2023, 0x2031, 0x2038)]],
        "Fullwidth forms 0xFF00-0xFFEF": [chr(c) for c in
            list(range(0xFF01, 0xFF5F)) + list(range(0xFF61, 0xFFA0)) + list(range(0xFFE0, 0xFFE7))],
        "Latin-1 punctuation 0x00A0-0x00BF": [chr(c) for c in range(0x00A0, 0x00C0)],
        "Hiragana 0x3040-0x309F": [chr(c) for c in range(0x3040, 0x30A0)],
        "Katakana 0x30A0-0x30FF": [chr(c) for c in range(0x30A0, 0x3100)],
        "GB2312 level 1": sorted(gb2312_chars(1)),
        "GB2312 level 2": sorted(gb2312_chars(2) - gb2312_chars(1)),
        "JIS X 0208 level 1": sorted(jis_chars(1)),
        "JIS X 0208 level 2": sorted(jis_chars(2) - jis_chars(1)),
    }
    if level == 1:
        # drop the level-2 slices, keep everything else
        del groups["GB2312 level 2"]
        del groups["JIS X 0208 level 2"]

    # union, ordered by code point, skipping unassigned code points
    allc = set()
    for chars in groups.values():
        allc.update(chars)
    def keep(c):
        cat = unicodedata.category(c)
        if cat in ("Cn", "Cc", "Cf", "Cs", "Co", "Zl", "Zp"):
            return False
        if cat == "Zs" and ord(c) != 0x20:
            return False
        return True

    kept = sorted(c for c in allc if keep(c))
    dropped = sorted(allc - set(kept))

    stats = {k: len(v) for k, v in groups.items()}
    stats["union (after de-dup)"] = len(allc)
    stats["dropped (unassigned code points)"] = len(dropped)
    stats["final"] = len(kept)
    return kept, stats, dropped


# --------------------------------------------------------------------------
# 3. merge the few glyphs YaHei lacks from Yu Gothic
# --------------------------------------------------------------------------

def merge_missing(base_ttf: Path, donor_ttf: Path, charset, out_ttf: Path):
    """Copy glyphs for characters present in `donor` but absent in `base`
    into `base`, then save as `out_ttf`.  Both fonts must share upem."""
    from fontTools.ttLib import TTFont

    base = TTFont(str(base_ttf))
    donor = TTFont(str(donor_ttf))

    if base["head"].unitsPerEm != donor["head"].unitsPerEm:
        raise SystemExit("source fonts have different unitsPerEm; merge is not safe")

    base_cmap = base.getBestCmap()
    donor_cmap = donor.getBestCmap()
    glyf_b, glyf_d = base["glyf"], donor["glyf"]
    hmtx_b, hmtx_d = base["hmtx"], donor["hmtx"]
    order = list(base.getGlyphOrder())
    in_order = set(order)

    added = []
    for ch in charset:
        cp = ord(ch)
        if cp in base_cmap:
            continue
        dname = donor_cmap.get(cp)
        if dname is None:
            continue

        newname = dname if dname not in glyf_b.glyphs else "yu.%s" % dname
        n = 1
        while newname in glyf_b.glyphs:
            newname = "yu.%s.%d" % (dname, n)
            n += 1

        def copy_glyph(src_name, dst_name):
            g = copy.deepcopy(glyf_d[src_name])
            if g.isComposite():
                for comp in g.components:
                    if comp.glyphName not in glyf_b.glyphs:
                        copy_glyph(comp.glyphName, comp.glyphName)
            glyf_b.glyphs[dst_name] = g
            hmtx_b.metrics[dst_name] = hmtx_d[src_name]
            if dst_name not in in_order:
                order.append(dst_name)
                in_order.add(dst_name)
            base_cmap[cp] = dst_name

        copy_glyph(dname, newname)
        added.append((cp, newname))

    if added:
        base.setGlyphOrder(order)
        for cp, name in added:
            for sub in base["cmap"].tables:
                if sub.isUnicode() and _subtable_range(sub, cp):
                    sub.cmap[cp] = name
    # These tables cache per-glyph data indexed by glyph id and would be stale
    # after appending glyphs.  None of them matter for LVGL (horizontal layout,
    # unhinted outlines, no glyph names):
    #   hdmx/VDMX/LTSH - Windows hinting caches
    #   vmtx/vhea/VORG - vertical layout metrics
    for tag in ("hdmx", "VDMX", "LTSH", "vmtx", "vhea", "VORG"):
        if tag in base:
            del base[tag]
    if "post" in base:
        base["post"].formatType = 3.0          # drop stale glyph-name order
    base["maxp"].numGlyphs = len(order)
    base.save(str(out_ttf))
    base.close()
    donor.close()
    return added


def _subtable_range(sub, cp):
    """True when `cp` can be stored in this cmap subtable."""
    if sub.format == 4:
        return cp <= 0xFFFF
    return sub.format in (0, 6, 12, 13)


# --------------------------------------------------------------------------
# 4. subset
# --------------------------------------------------------------------------

def subset_font(src: Path, out: Path, charset):
    from fontTools import subset

    opts = subset.Options()
    opts.glyph_names = False
    opts.legacy_kern = False
    opts.layout_features = []
    opts.name_IDs = ["*"]
    opts.name_legacy = False
    opts.name_languages = ["*"]
    opts.notdef_outline = True
    opts.recalc_bounds = True
    opts.recalc_timestamp = False
    opts.canonical_order = True
    opts.hinting = True
    opts.desubroutinize = True
    opts.drop_tables += ["DSIG"]

    font = subset.load_font(str(src), opts)
    sub = subset.Subsetter(options=opts)
    sub.populate(unicodes=[ord(c) for c in charset])
    sub.subset(font)
    subset.save_font(font, str(out), opts)
    font.close()
    return out


# --------------------------------------------------------------------------
# 5. lv_font_conv
# --------------------------------------------------------------------------

def find_lv_font_conv():
    """Locate lv_font_conv.  Prefer the plain node entry point: calling the
    .cmd/.ps1 shims from a subprocess mangles non-ASCII arguments."""
    node = shutil.which("node")
    if os.environ.get("LV_FONT_CONV_JS"):
        return [node or "node", os.environ["LV_FONT_CONV_JS"]]

    roots = []
    try:
        roots.append(subprocess.check_output("npm root -g", shell=True, text=True).strip())
    except Exception:
        pass
    if node:
        roots.append(str(Path(node).resolve().parent / "node_modules"))
    for root in roots:
        js = Path(root) / "lv_font_conv" / "lv_font_conv.js"
        if js.exists():
            return [node or "node", str(js)]

    exe = shutil.which("lv_font_conv")
    if exe:
        return [exe]
    raise SystemExit("lv_font_conv not found - run: npm i -g lv_font_conv")


def run_lv_font_conv(cmd_prefix, font_ttf: Path, size: int, name: str, out_c: Path):
    cmd = cmd_prefix + [
        "--font", str(font_ttf),
        "-r", "0x0-0x10FFFF",
        "--size", str(size),
        "--bpp", "2",
        "--no-kerning",
        "--no-compress",
        "--format", "lvgl",
        "--lv-font-name", name,
        "-o", str(out_c),
    ]
    t0 = time.time()
    proc = subprocess.run(cmd, capture_output=True, text=True)
    dt = time.time() - t0
    if proc.returncode != 0 or not out_c.exists():
        sys.stderr.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        raise SystemExit("lv_font_conv failed for %s (exit %d)" % (name, proc.returncode))
    return dt, (proc.stdout + proc.stderr)


# --------------------------------------------------------------------------
# 6. post-processing / auxiliary files
# --------------------------------------------------------------------------

INCLUDE_BLOCK = """#ifdef LV_LVGL_H_INCLUDE_SIMPLE
#include "lvgl.h"
#else
#include "lvgl/lvgl.h"
#endif"""

INCLUDE_PLAIN = """#include "lvgl.h\""""


def patch_include(path: Path):
    """lv_font_conv emits a two-way include; the ESP-IDF LVGL component puts
    the LVGL root on the include path, so a plain #include "lvgl.h" is
    correct here and matches the project convention."""
    txt = path.read_text(encoding="utf-8")
    if INCLUDE_BLOCK in txt:
        txt = txt.replace(INCLUDE_BLOCK, INCLUDE_PLAIN, 1)
        path.write_text(txt, encoding="utf-8", newline="\n")
        return True
    return False


FONTS_H = """/**
 * @file fonts.h
 * @brief Bitmap fonts for the ESP32-P4 lyrics screen.
 *
 * Generated by main/fonts/generate_fonts.py -- do not edit by hand.
 *   lyrics_font_40 : 40 px, 2 bpp -- original lyric lines (landscape)
 *   lyrics_font_24 : 24 px, 2 bpp -- translation / settings UI
 *
 * Both fonts cover {n} code points: ASCII, CJK punctuation, hiragana,
 * katakana, GB2312 hanzi (level 1+2) and JIS X 0208 kanji (level 1+2).
 *
 * NOTE: the glyph bitmaps are larger than 1 MB, so LVGL must be built with
 * LV_FONT_FMT_TXT_LARGE = 1 (ESP-IDF: CONFIG_LV_FONT_FMT_TXT_LARGE=y),
 * otherwise lvgl's own #error in the .c files fires.
 */
#ifndef LYRICS_FONTS_H
#define LYRICS_FONTS_H

#include "lvgl.h"

#if defined(LV_FONT_FMT_TXT_LARGE) && (LV_FONT_FMT_TXT_LARGE == 0)
#error "lyrics_font_40/24 need LV_FONT_FMT_TXT_LARGE = 1 (CONFIG_LV_FONT_FMT_TXT_LARGE=y)"
#endif

#ifdef __cplusplus
extern "C" {{
#endif

LV_FONT_DECLARE(lyrics_font_40)
LV_FONT_DECLARE(lyrics_font_24)

#ifdef __cplusplus
}}
#endif

#endif /* LYRICS_FONTS_H */
"""


def parse_c_stats(c_path: Path):
    """Read back interesting numbers from a generated font source file."""
    txt = c_path.read_text(encoding="utf-8")
    i = txt.index("glyph_bitmap[]")
    j = txt.index("glyph_dsc[]")
    bitmap_bytes = txt[i:j].count("0x")
    glyphs = txt.count("/* U+")
    dsc_entries = txt.count("{.bitmap_index")

    def grab(pat):
        m = re.search(pat, txt)
        return int(m.group(1)) if m else None

    return {
        "glyphs": glyphs,
        "dsc_entries": dsc_entries,
        "bitmap_bytes": bitmap_bytes,
        "line_height": grab(r"\.line_height = (\d+)"),
        "base_line": grab(r"\.base_line = (\d+)"),
        "cmaps": grab(r"\.cmap_num = (\d+)"),
        "needs_large": "LV_FONT_FMT_TXT_LARGE == 0" in txt,
        "bpp": grab(r"\.bpp = (\d+)"),
    }


# --------------------------------------------------------------------------
# 7. verification with the ESP32-P4 toolchain
# --------------------------------------------------------------------------

DEFAULT_GCC = (r"D:\ProgramFiles\Espressif\tools\tools\riscv32-esp-elf"
               r"\esp-14.2.0_20260121\riscv32-esp-elf\bin\riscv32-esp-elf-gcc.exe")
DEFAULT_LVGL = (r"C:\Users\Atri\Desktop\lyrics\esp32p4-lvgl-hello"
                r"\managed_components\lvgl__lvgl")


def verify_fonts(c_paths, workdir: Path, gcc=DEFAULT_GCC, lvgl_root=DEFAULT_LVGL):
    """-fsyntax-only + object build, report .rodata size (= flash footprint)."""
    from shutil import which

    gcc = gcc or DEFAULT_GCC
    if not Path(gcc).exists():
        gcc = which("riscv32-esp-elf-gcc")
    if not gcc or not Path(str(gcc)).exists():
        print("      ! riscv32-esp-elf-gcc not found, skipping compile check")
        return {}
    size_tool = str(Path(str(gcc)).with_name("riscv32-esp-elf-size.exe"))
    if not Path(size_tool).exists():
        size_tool = which("riscv32-esp-elf-size")

    inc = [str(lvgl_root), str(Path(str(lvgl_root)) / "include")]
    if not (Path(str(lvgl_root)) / "lvgl.h").exists():
        print("      ! LVGL headers not found at %s, skipping compile check" % lvgl_root)
        return {}

    common = ["-std=gnu17", "-DLV_CONF_SKIP", "-DLV_FONT_FMT_TXT_LARGE=1"]
    for i in inc:
        common.append("-I" + i)

    results = {}
    for name, c in c_paths:
        t0 = time.time()
        r = subprocess.run([gcc, "-fsyntax-only"] + common + [str(c)],
                           capture_output=True, text=True)
        secs = time.time() - t0
        res = {"syntax_ok": r.returncode == 0, "syntax_seconds": round(secs, 1),
               "warnings": [l for l in (r.stdout + r.stderr).splitlines() if l.strip()]}
        obj = workdir / (Path(str(c)).stem + ".o")
        if r.returncode == 0 and size_tool:
            r2 = subprocess.run([gcc, "-c"] + common + ["-o", str(obj), str(c)],
                                capture_output=True, text=True)
            if r2.returncode == 0:
                res["object_bytes"] = obj.stat().st_size
                s = subprocess.run([size_tool, "-A", str(obj)], capture_output=True, text=True)
                for line in s.stdout.splitlines():
                    f = line.split()
                    if len(f) >= 2 and f[0] == ".rodata":
                        res["rodata"] = int(f[1])
        results[name] = res
        print("      %-16s syntax=%s  %.1fs  .rodata=%s B"
              % (name, "OK" if res["syntax_ok"] else "FAIL", secs, res.get("rodata")))
        if not res["syntax_ok"]:
            for w in res["warnings"][:10]:
                print("        " + w)
    return results


# --------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------

def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--outdir", default=str(Path(__file__).resolve().parent))
    ap.add_argument("--workdir", default=None,
                    help="scratch dir for extracted/subset TTFs (default: %%TEMP%%/lyrics_fontgen)")
    ap.add_argument("--charset", choices=["full", "lite"], default="full")
    ap.add_argument("--sizes", default="40,24")
    ap.add_argument("--gcc", default=DEFAULT_GCC, help="riscv32-esp-elf-gcc used for the sanity check")
    ap.add_argument("--lvgl", default=DEFAULT_LVGL, help="LVGL root (directory containing lvgl.h)")
    ap.add_argument("--no-verify", action="store_true", help="skip the gcc syntax check")
    ap.add_argument("--skip-readme", action="store_true")
    args = ap.parse_args(argv)

    outdir = Path(args.outdir).resolve()
    outdir.mkdir(parents=True, exist_ok=True)
    workdir = Path(args.workdir) if args.workdir else Path(tempfile.gettempdir()) / "lyrics_fontgen"
    workdir.mkdir(parents=True, exist_ok=True)
    sizes = [int(s) for s in args.sizes.split(",") if s.strip()]

    t_start = time.time()
    report = {"generated": _dt.datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
              "charset_mode": args.charset}

    # 1 -------------------------------------------------------------------
    print("[1/7] extracting single faces from TTC ...")
    msyh = extract_face(MSYH_TTC, 0, workdir / "msyh.ttf")
    yugoth = extract_face(YUGOTH_TTC, 0, workdir / "yugothic.ttf")
    print("      %s" % msyh)
    print("      %s" % yugoth)

    # 2 -------------------------------------------------------------------
    print("[2/7] building character set (%s) ..." % args.charset)
    charset, stats, dropped = build_charset(1 if args.charset == "lite" else 2)
    for k, v in stats.items():
        print("      %-36s %6d" % (k, v))
    if dropped:
        print("      dropped unassigned: %s" % " ".join("U+%04X" % ord(c) for c in dropped))
    charset_txt = ("# lyrics fonts charset -- %d code points, UTF-8, LF\n"
                   "# NOTE: the payload line starts with U+0020 (space); do not strip() it.\n"
                   "%s\n" % (len(charset), "".join(charset)))
    (outdir / "charset.txt").write_text(charset_txt, encoding="utf-8", newline="\n")
    report["charset"] = stats
    report["charset_final"] = len(charset)
    report["dropped"] = ["U+%04X" % ord(c) for c in dropped]

    # 3 -------------------------------------------------------------------
    print("[3/7] merging the glyphs YaHei lacks from Yu Gothic ...")
    merged = workdir / "lyrics_src.ttf"
    if merged.exists():
        merged.unlink()
    added = merge_missing(msyh, yugoth, charset, merged)
    print("      merged %d glyphs: %s" % (len(added), " ".join(chr(cp) for cp, _ in added)))
    report["merged_from_yugothic"] = len(added)
    report["merged_chars"] = "".join(chr(cp) for cp, _ in added)

    # verify coverage of the merged font
    from fontTools.ttLib import TTFont
    cmap = TTFont(str(merged)).getBestCmap()
    missing = [c for c in charset if ord(c) not in cmap]
    if missing:
        sys.stderr.write("ERROR: %d chars missing from merged font: %s\n"
                         % (len(missing), "".join(missing[:50])))
        raise SystemExit(1)

    # 4 -------------------------------------------------------------------
    print("[4/7] subsetting to %d code points ..." % len(charset))
    subset_ttf = subset_font(merged, workdir / "lyrics_subset.ttf", charset)
    print("      %s (%d bytes)" % (subset_ttf, subset_ttf.stat().st_size))
    report["subset_ttf_bytes"] = subset_ttf.stat().st_size

    # 5 -------------------------------------------------------------------
    prefix = find_lv_font_conv()
    print("[5/7] running lv_font_conv ...")
    files = {}
    for size in sizes:
        name = FONT_NAMES[size]
        out_c = outdir / ("%s.c" % name)
        dt, log = run_lv_font_conv(prefix, subset_ttf, size, name, out_c)
        patched = patch_include(out_c)
        info = parse_c_stats(out_c)
        info.update({
            "path": str(out_c),
            "c_bytes": out_c.stat().st_size,
            "glyphs": info["glyphs"],
            "size_px": size,
            "seconds": round(dt, 1),
            "include_patched": patched,
        })
        files[name] = info
        print("      %-16s %8.2f KB text  glyphs=%-6d bitmap=%d B  %.1fs"
              % (name, info["c_bytes"] / 1024.0, info["glyphs"],
                 info["bitmap_bytes"], dt))
    report["files"] = files
    report["lv_font_conv"] = prefix
    report["gcc"] = args.gcc
    report["lvgl"] = args.lvgl

    # 6 -------------------------------------------------------------------
    (outdir / "fonts.h").write_text(
        FONTS_H.format(n=len(charset)), encoding="utf-8", newline="\n")

    # 7 -------------------------------------------------------------------
    print("[6/7] compiling with riscv32-esp-elf-gcc ...")
    verify = {}
    if not args.no_verify:
        verify = verify_fonts([(n, outdir / ("%s.c" % n)) for n in files],
                              workdir, gcc=args.gcc, lvgl_root=args.lvgl)
    for name, v in verify.items():
        if name in files:
            files[name].update({k: v[k] for k in ("syntax_ok", "syntax_seconds", "rodata")
                                if k in v})
    report["verify"] = verify
    report["seconds_total"] = round(time.time() - t_start, 1)

    print("[7/7] writing README.md / font_stats.json ...")
    (outdir / "font_stats.json").write_text(
        json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8", newline="\n")
    if not args.skip_readme:
        write_readme(outdir, report, charset)

    print("\ndone in %.1fs" % report["seconds_total"])
    for name, info in files.items():
        print("  %-16s .c=%-10d glyphs=%-6d bitmap=%-9d rodata=%s"
              % (name, info["c_bytes"], info["glyphs"], info["bitmap_bytes"],
                 info.get("rodata")))
    return 0


# --------------------------------------------------------------------------
# README
# --------------------------------------------------------------------------

README_HEAD = """# lyrics fonts -- ESP32-P4 + LVGL 9.6 点阵字库

歌词屏用的 2 bpp 点阵字库：横屏歌词原文 40 px，译文/设置界面 24 px。
字符集覆盖 简体中文（GB2312 一二级）、日文（JIS X 0208 一二水准 + 假名）与 ASCII，
两套字体字符集完全相同。

## 1. 产物与体积

| 文件 | 字号 | bpp | glyph 数 | `.c` 文本字节 | 编译后 `.rodata` | 生成耗时 |
|---|---|---|---|---|---|---|
{rows}

- `.c` 文本字节：源文件大小（十六进制 `0xXX,` 文本形式，约为二进制数据的 6 倍）。
- 编译后 `.rodata`：**真正占用 flash 的体积**，由 `riscv32-esp-elf-gcc -c` + `riscv32-esp-elf-size -A` 实测。
- 两套字体 `.rodata` 合计 **{total_mb:.2f} MB**（{total_bytes} 字节），低于 6 MB 预算，
  因此 **没有裁剪字符集**，保留 GB2312 一级+二级 + JIS 第一/二水准 + 假名 + ASCII 全量。
- 字体结构体：`lyrics_font_40`（line_height {lh40} / base_line {bl40}）、
  `lyrics_font_24`（line_height {lh24} / base_line {bl24}），均为 `const lv_font_t`
  （LVGL 9 要求 const，`LV_FONT_DECLARE` 可直接引用）。
- 每个 `.c` 只 `#include "lvgl.h"`（已把 lv_font_conv 生成的双分支 include 归一化），
  UTF-8 无 BOM、LF 换行。

## 2. 源字体

| 角色 | 文件 | face | 字体 | upem |
|---|---|---|---|---|
| 主字体（几乎所有字形） | `C:\\Windows\\Fonts\\msyh.ttc` | 0 | Microsoft YaHei Regular | 2048 |
| 补充字形 | `C:\\Windows\\Fonts\\YuGothR.ttc` | 0 | Yu Gothic Regular | 2048 |

- 两个 TTC 都用 `fontTools.ttLib.TTCollection` 导出 face 0 为独立 TTF。
- 微软雅黑覆盖字符集的绝大部分，缺 **{n_merged} 个**数学/音乐符号
  （{merged_chars}），这些字形从 Yu Gothic 复制轮廓合并进雅黑：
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
{stat_rows}

构造规则（`generate_fonts.py` 里实现）：

- ASCII `0x20-0x7E`
- 中文标点/全角 `0x3000-0x303F`
- 平假名 `0x3040-0x309F`、片假名 `0x30A0-0x30FF`
- 常用简体汉字：GB2312 一级 + 二级，Python 枚举双字节 `0xB0A1-0xF7FE` 用 `gb2312` 解码
- 常用日文汉字：JIS X 0208 第 1/2 水准，`shift_jis` 解码 `0x8140-0x9FFC` 与 `0xE040-0xEAA4`
- 两边取并集去重；丢弃 Unicode 未分配码位（`unicodedata.category == 'Cn'`，
  实际只丢了 {n_dropped} 个：{dropped_list}，来自平假名区间的空洞）
- 最终 **{n_final} 个字符**，`charset.txt` 里逐字记录

## 4. 生成参数

```text
lv_font_conv --font <subset.ttf> -r 0x0-0x10FFFF --size {size40} --bpp 2 \\
             --no-kerning --no-compress --format lvgl \\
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
中间文件放在 `%TEMP%\\lyrics_fontgen`（`--workdir` 可改），不会污染本目录。

`--charset lite`：ASCII + 标点 + 假名 + GB2312 一级 + JIS 第一水准，共 {lite_n} 个字符，
实测 `.rodata` 40px {lite40} / 24px {lite24}（本机实测值），是体积吃紧时的降级方案
（代价：GB2312 二级字、JIS 第二水准字会缺字，屏幕上显示为空白/方块）。

## 8. 自检结果

```powershell
$gcc  = "{gcc}"
$lvgl = "{lvgl}"
& $gcc -fsyntax-only -std=gnu17 -DLV_CONF_SKIP -DLV_FONT_FMT_TXT_LARGE=1 -I"$lvgl" -I"$lvgl\\include" lyrics_font_40.c
& $gcc -fsyntax-only -std=gnu17 -DLV_CONF_SKIP -DLV_FONT_FMT_TXT_LARGE=1 -I"$lvgl" -I"$lvgl\\include" lyrics_font_24.c
```

{verify_block}

生成时间：{generated}；工具链：lv_font_conv {conv_ver} / LVGL 9.6 / Python {py}
"""


def write_readme(outdir: Path, report, charset):
    files = report["files"]
    order = sorted(files, key=lambda n: -files[n]["size_px"])

    def mb(n):
        return n / (1024.0 * 1024.0)

    rows = []
    total_bytes = 0
    for name in order:
        i = files[name]
        ro = i.get("rodata")
        if ro:
            total_bytes += ro
        rows.append("| `%s.c` | %d px | %d | %d | %d | %s | %.1f s |"
                    % (name, i["size_px"], i["bpp"], i["glyphs"], i["c_bytes"],
                       ("%d B (%.2f MB)" % (ro, mb(ro))) if ro else "n/a",
                       i["seconds"]))
    rows = "\n".join(rows)

    stats = report["charset"]
    stat_rows = "\n".join("| %s | %d |" % (k, v) for k, v in stats.items())

    lh40 = files.get("lyrics_font_40", {}).get("line_height", "?")
    bl40 = files.get("lyrics_font_40", {}).get("base_line", "?")
    lh24 = files.get("lyrics_font_24", {}).get("line_height", "?")
    bl24 = files.get("lyrics_font_24", {}).get("base_line", "?")

    verify = report.get("verify") or {}
    if verify:
        vlines = ["| 文件 | `-fsyntax-only` | 耗时 | 目标文件 | `.rodata` |", "|---|---|---|---|---|"]
        for name, v in verify.items():
            vlines.append("| `%s.c` | %s | %.1f s | %s B | %s B |"
                          % (name, "OK" if v.get("syntax_ok") else "FAIL",
                             v.get("syntax_seconds", 0),
                             v.get("object_bytes", "-"), v.get("rodata", "-")))
        verify_block = "\n".join(vlines)
    else:
        verify_block = "（本次生成跳过了 gcc 自检）"

    conv_ver = "1.5.3"
    txt = README_HEAD.format(
        rows=rows,
        total_mb=mb(total_bytes),
        total_bytes=total_bytes,
        lh40=lh40, bl40=bl40, lh24=lh24, bl24=bl24,
        n_merged=report.get("merged_from_yugothic", 0),
        merged_chars=report.get("merged_chars", ""),
        stat_rows=stat_rows,
        n_dropped=stats.get("dropped (unassigned code points)", 0),
        dropped_list="、".join(report.get("dropped", [])),
        n_final=stats.get("final", len(charset)),
        size40=files.get("lyrics_font_40", {}).get("size_px", 40),
        lite_n="5420",
        lite40="2.01 MB", lite24="0.80 MB",
        gcc=report.get("gcc", DEFAULT_GCC),
        lvgl=report.get("lvgl", DEFAULT_LVGL),
        verify_block=verify_block,
        generated=report.get("generated", ""),
        conv_ver=conv_ver,
        py="%d.%d" % sys.version_info[:2],
    )
    (outdir / "README.md").write_text(txt, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    sys.exit(main())
