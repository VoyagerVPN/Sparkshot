# Sparkshot

<img src="assets/Sparkshot.svg" alt="Sparkshot logo" width="64">

**English** · [Русский](README.ru.md)

Portable screenshot and annotation tool for Windows x64.

[Download Sparkshot 0.2.0 for Windows x64](https://github.com/VoyagerVPN/Sparkshot/releases/tag/v0.2.0) · [Benchmarks](#benchmarks) · [Features](#feature-comparison) · [Build Sparkshot](#build-from-source)

## Quick start

1. Run `Sparkshot.exe` and start a capture from its icon in the Windows notification area.
2. Drag to select an area. Use the editor toolbar to add annotations, then choose **Copy** or **Save**.

In Settings, choose the capture shortcut, PNG folder and interface language.

## Editor tools

- **Draw:** pencil, line, arrow, rectangle, ellipse and fill.
- **Annotate:** text, numbered markers and pixelation.
- **Refine:** eraser, magnified eyedropper, undo and redo.

Move or resize the selection before saving. Use **Ctrl + Z** to undo and **Ctrl + Y** or **Ctrl + Shift + Z** to redo. Sparkshot numbers saved PNGs and keeps earlier captures.

## Benchmarks

Medians across 5 randomized interleaved rounds on Windows 11 Pro 26H1 (Ryzen 5 7500F, RTX 3080, 3 monitors `6400×2015`: `2560×1440 @ 165 Hz` + `1920×1080 @ 60 Hz` + `1920×1200 @ 59 Hz`) capturing an identical deterministic UI, ClearType text, and photo-noise scene:

| App | Disk size | Tray / Capture RAM | Warm open `1440p` / `1080p` | Copy `2200×1200` | Save PNG `2200×1200` | 165 Hz drag `p95` |
|---|---:|---:|---:|---:|---:|---:|
| **Sparkshot 0.2.0** | **0.56 MB** *(0 DLL)* | **15.2 / 49.6 MB** | **29.7 / 29.6 ms** | **44.1 ms** *(PNG 1,386 KB)* | **43.4 ms** *(1,386 KB)* | **6.59 ms** *(0 drops)* |
| **ShareX 22.5.0** | 516.8 MB *(823 DLL)* | 199.7 / 413.7 MB | 112.9 / 112.5 ms | 261.7 ms *(PNG 1,627 KB)* | 147.7 ms *(1,634 KB)* | 6.87 ms *(0 drops)* |
| **Greenshot 1.3.328** | 9.41 MB *(54 DLL)* | 65.8 / 256.2 MB | 152.2 / 154.1 ms | 100.3 ms *(PNG 2,267 KB)* | 106.2 ms *(2,267 KB)* | 6.82 ms *(3 after-drops)* |
| **Lightshot 5.5.0.7** | 1.05 MB *(2 DLL)* | 27.8 / 130.1 MB | 185.1 / 188.4 ms | 30.1 ms *(no PNG)* | Save As dialog only | 6.73 ms *(0 drops)* |
| **Flameshot 15.0.0** *(1 mon.\*)* | 95.04 MB *(32 DLL)* | 39.3 / 112.5 MB | 332.2 / 331.7 ms | 160.7 ms *(no PNG)* | Save As dialog only | 6.86 ms *(0 drops)* |
| **Win11 Snipping Tool** | 584.6 MB *(44 DLL)* | 120.0 / 306.3 MB | —\*\* | —\*\* | —\*\* | —\*\* |

<details>
<summary>Detailed results (1080p vs 1440p, small/large regions, IQR/P95, RAM, and methodology)</summary>

### Methodology

- **Interleaved rounds:** 5 rounds with randomized tool order and cooldown pauses between participants.
- **Identical pixels:** A deterministic scene with UI panels, ClearType text, gradients, and procedural noise rendered on both the `1440p` and `1080p` displays so PNG compression and export times compare identical input.
- **Fair competitor settings:** Greenshot default `CaptureDelay=100` set to `0`; ShareX triggered via native `Ctrl+PrintScreen` (no CLI spawn overhead) with sounds, toast notifications, and update checks disabled; real mouse selection via Win32 `SendInput`.
- **Cold vs Warm & statistics:** Cold first capture after launch tracked separately (`n=5`), followed by 1 discarded warmup and 4 timed captures per monitor per round (`n=20` on `1440p`, `n=20` on `1080p`). Medians, `IQR`, and `p95` computed on pooled raw samples.

### Overlay open latency

| App | Disk (files / DLLs) | Cold `1440p` (`n=5`) | Warm `1440p` (`n=20`) | Warm `1080p` (`n=20`) |
|---|---:|---:|---:|---:|
| **Sparkshot 0.2.0** | **0.56 MB** *(1 / 0)* | 212.8 ms *(IQR 6.6)* | **29.7 ms** *(IQR 9.5, p95 32.9)* | **29.6 ms** *(IQR 2.5, p95 33.0)* |
| **ShareX 22.5.0** | 516.8 MB *(856 / 823)* | 242.4 ms *(IQR 1.8)* | 112.9 ms *(IQR 6.3, p95 124.1)* | 112.5 ms *(IQR 14.6, p95 119.5)* |
| **Greenshot 1.3.328** | 9.41 MB *(284 / 54)* | 315.8 ms *(IQR 9.0)* | 152.2 ms *(IQR 9.2, p95 179.1)* | 154.1 ms *(IQR 9.0, p95 160.8)* |
| **Lightshot 5.5.0.7** | 1.05 MB *(3 / 2)* | **202.8 ms** *(IQR 2.2)* | 185.1 ms *(IQR 9.6, p95 191.8)* | 188.4 ms *(IQR 6.4, p95 195.6)* |
| **Flameshot 15.0.0** *(1 mon.\*)* | 95.04 MB *(85 / 32)* | 328.2 ms *(IQR 7.9)* | 332.2 ms *(IQR 49.4, p95 433.0)* | 331.7 ms *(IQR 102.0, p95 434.8)* |
| **Win11 Snipping Tool** | 584.6 MB *(340 / 44)* | —\*\* | —\*\* | —\*\* |

### Copy to clipboard (time until clipboard ready & PNG payload)

| App | Clipboard formats | Small `400×300` (`1440p`) | Large `1600×900` (`1080p`) | Large `2200×1200` (`1440p`) |
|---|---|---:|---:|---:|
| **Sparkshot 0.2.0** | `DIB + DIBV5 + PNG` | **27.2 ms** *(11.2 KB)* | **28.7 ms** *(762 KB)* | **44.1 ms** *(1,386 KB)* |
| **Greenshot 1.3.328** | `DIB + DIBV5 + PNG` | 54.2 ms *(11.9 KB)* | 65.7 ms *(1,201 KB)* | 100.3 ms *(2,267 KB)* |
| **ShareX 22.5.0** | `DIB + DIBV5 + PNG` | 52.3 ms *(16.4 KB)* | 164.7 ms *(892 KB)* | 261.7 ms *(1,627 KB)* |
| **Lightshot 5.5.0.7** | `DIB + DIBV5` *(no PNG)* | 34.5 ms | 35.1 ms | 30.1 ms *(no PNG)* |
| **Flameshot 15.0.0** | `DIB + DIBV5` *(no PNG)* | 26.3 ms | 95.9 ms | 160.7 ms *(no PNG)* |

### 1-click Save PNG to disk (identical pixels)

| App | `1080p` (`1600×900`) | `1440p` (`2200×1200`) |
|---|---:|---:|
| **Sparkshot 0.2.0** | **29.3 ms** *(IQR 0.8)* · **760.8 KB** | **43.4 ms** *(IQR 1.8)* · **1,386.2 KB** |
| **Greenshot 1.3.328** | 109.8 ms *(IQR 7.4)* · 1,201.0 KB *(+58%)* | 106.2 ms *(IQR 11.6)* · 2,267.1 KB *(+64%)* |
| **ShareX 22.5.0** | 119.1 ms *(IQR 6.9)* · 912.8 KB *(+20%)* | 147.7 ms *(IQR 3.2)* · 1,633.6 KB *(+18%)* |
| **Lightshot / Flameshot** | Save As dialog only | Save As dialog only |

### Memory (Working Set) & 165 Hz G-Sync smoothness

| App | Tray idle | Capture `6400×2015` | After `Esc` | Session peak | 165 Hz drag `p50 / p95 / max` (`n≈900`) | Drops `>15 ms` (`drag` / `after`) |
|---|---:|---:|---:|---:|---:|---:|
| **Sparkshot 0.2.0** | **15.2 MB** | **49.6 MB** | 48.9 MB | **111.3 MB** | **6.05 / 6.59 / 6.97 ms** | **0 / 0** |
| **Flameshot 15.0.0** *(1 mon.\*)* | 39.3 MB | 112.5 MB | 39.2 MB | 168.9 MB | 6.04 / 6.86 / 7.66 ms | 0 / 0 |
| **Lightshot 5.5.0.7** | 27.8 MB | 130.1 MB | **31.8 MB** | 278.4 MB | 6.07 / 6.73 / 7.96 ms | 0 / 0 |
| **Greenshot 1.3.328** | 65.8 MB | 256.2 MB | 120.9 MB | 345.1 MB | 6.05 / 6.82 / 13.94 ms | 0 / 3 *(max 16.9 ms)* |
| **Win11 Snipping Tool** | 120.0 MB | 306.3 MB | 306.5 MB | 410.9 MB | —\*\* | —\*\* |
| **ShareX 22.5.0** | 199.7 MB | 413.7 MB | 316.2 MB | 527.4 MB | 6.05 / 6.87 / 12.41 ms | 0 / 0 |

### Notes

- **Cold first capture:** Lightshot is ~10 ms faster on the very first capture after launch (`202.8` vs `212.8 ms`) because Sparkshot defers Direct3D/DirectComposition initialization until first use to keep idle tray RAM at `15.2 MB`. After first use, Sparkshot keeps the GPU context warm (`48.9 MB` after `Esc`) and opens in `~29.7 ms`.
- **Clipboard formats:** Lightshot and Flameshot only place uncompressed `DIB`/`DIBV5` on the clipboard (no PNG encoding), whereas Sparkshot, Greenshot, and ShareX also encode and write `PNG`.
- \* **Flameshot 15.0.0** prompts to pick a single display before each capture on multi-monitor Windows and holds only one monitor in memory rather than the full `6400×2015` desktop.
- \*\* **Windows 11 Snipping Tool** renders a protected system overlay (`ZBID`/`WDA_EXCLUDEFROMCAPTURE`) that external Win32/GDI timing probes cannot observe, so only disk footprint and RAM (`SnippingTool.exe` + `ScreenClippingHost.exe`) are reported.

</details>

## Feature comparison

Using **Sparkshot 0.2.0** as the baseline against the same tested versions (`ShareX 22.5.0`, `Win11 Snipping Tool 11.2610`, `Greenshot 1.3.328`, `Flameshot 15.0.0`, `Lightshot 5.5.0.7`), sorted from most checkmarks (top-left) to fewest (bottom-right):

| Feature | Sparkshot | ShareX | Snipping Tool | Greenshot | Flameshot | Lightshot |
|---|:---:|:---:|:---:|:---:|:---:|:---:|
| Pen, line, arrow & rectangle | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Undo & Redo (`Ctrl+Z` / `Ctrl+Y`) | ✅ | ✅ | ✅ | ✅ | ✅ | ❌ |
| Ellipse / circle tool | ✅ | ✅ | ✅ | ✅ | ✅ | ❌ |
| All monitors captured at once | ✅ | ✅ | ✅ | ✅ | ❌ | ✅ |
| Typed text annotations | ✅ | ✅ | ❌ | ✅ | ✅ | ✅ |
| Save PNG without Save As dialog | ✅ | ✅ | ✅ | ✅ | ❌ | ❌ |
| PNG + DIB on clipboard | ✅ | ✅ | ✅ | ✅ | ❌ | ❌ |
| Numbered step markers (`1, 2, 3…`) | ✅ | ✅ | ❌ | ✅ | ✅ | ❌ |
| Mosaic pixelate redaction | ✅ | ✅ | ❌ | ✅ | ✅ | ❌ |
| Saved custom color palette | ✅ | ✅ | ❌ | ✅ | ✅ | ❌ |
| Inline editing on overlay (no 2nd window) | ✅ | ✅ | ❌ | ❌ | ✅ | ✅ |
| Dedicated Eraser tool | ✅ | ✅ | ✅ | ❌ | ❌ | ❌ |
| Magnified eyedropper | ✅ | ✅ | ✅ | ❌ | ❌ | ❌ |
| Auto HDR → SDR tone mapping | ✅ | ❌ | ✅ | ❌ | ❌ | ❌ |
| Native Windows 11 UI & High Contrast | ✅ | ❌ | ✅ | ❌ | ❌ | ❌ |
| Flood fill in overlay | ✅ | ❌ | ❌ | ❌ | ❌ | ❌ |
| Single portable EXE, 0 DLLs (< 1 MB) | ✅ | ❌ | ❌ | ❌ | ❌ | ❌ |

> **What Sparkshot leaves out:** if you need a bloated all-in-one suite with cloud uploaders, video/GIF recording, scrolling capture, OCR, window snap, delay timers, pin-to-screen, or a layered vector editor, Sparkshot isn't for you. It does everyday screenshots and markup fast and well, with nothing extra.

## Build from source

Install Visual Studio 2026 Build Tools in the default location with MSVC x64, Windows SDK, CMake and Ninja.

```cmd
build.cmd
```

Run `.cache/build/Sparkshot.exe`.
