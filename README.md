# HazardBytes

Free, open-source (MIT), fast, low-memory, zero-account, zero-telemetry utilities built in C++20 for Windows first, then Android.

All 12 standalone apps share a unified **Machined Carbon + Hazard Amber** (Dark) and low-glare **Warm Vellum** (Light) UI, with Segoe UI Regular/Bold + Consolas Monospace typography, responsive wrapping toolbars, true 0% idle CPU (`SDL_WaitEvent`), and zero external runtime installers (only `hb_pdf.exe` ships with its companion Apache-2.0 `pdfium.dll`).

## What Each App Replaces & Why

| HazardBytes App | Replaces | Why |
| :--- | :--- | :--- |
| **Toolbox** (`hb_toolbox.exe`) | PortableApps.com Platform, UniGetUI/WingetUI *(for offline USB kits)*, NirLauncher | Rigid `.paf.exe` packaging, WinGet backend desyncs/version loops, and heavy polling. Toolbox is 100% offline-ready, enforces strict `SHA256SUMS.txt` verification, supports zero-trace `Run Once`, exports a portable USB kit, and lets you pin custom portable `.exe`s. |
| **Sweep** (`hb_sweep.exe` / `hb_sweep_cli.exe`) | CCleaner, WizTree *(commercial paid)*, WinDirStat *(slow)*, BleachBit *(risky defaults)*, Sysinternals Autoruns *(opaque/no undo)* | CCleaner became adware/telemetry/subscription nagware; WizTree is closed-source and paid commercially; WinDirStat crawls on modern SSDs. Sweep combines fast MFT/treemap analysis, OneDrive placeholder protection, safe preview-first cache & dev-artifact cleanup, hardlink-aware SHA-256 duplicates, startup auditing (`WinVerifyTrust` + baselines + Task Manager-synced toggles), and offline file triage in one on-demand tool. |
| **PDF** (`hb_pdf.exe` + `pdfium.dll`) | Adobe Acrobat Reader DC, Bluebeam Revu / PDF-XChange *(paid/heavy)*, SumatraPDF *(no markups)* | Acrobat is bloated with background updaters and cloud upsells; Bluebeam/PDF-XChange are expensive; SumatraPDF intentionally omits markups. `hb_pdf` pairs fast Apache-2.0 PDFium rendering with construction-grade markups, calibrated Measure/Area/Count takeoffs, Flatten submittal mode, AEC Tool Chest presets, Split/Red-Blue Diff, and Pages extract/merge. |
| **Convert** (`hb_convert.exe`) | FastStone Photo Resizer *(closed-source / paid commercially)*, Caesium, ExifCleaner, PowerToys Image Resizer | FastStone requires commercial licenses and has a dated UI; PowerToys shell extensions break across OS updates; ExifCleaner fails on non-standard headers. `hb_convert` offers multi-threaded EXIF auto-orient & GPS stripping, Target Max File Size binary search, FastStone-inspired Resize/Batch Rename/Adjust tabs, Rename-Only mode, Before/After preview, and zero-dep Image-to-PDF combine. |
| **Pad** (`hb_pad.exe`) | Windows Notepad *(AI/Copilot bloat)*, Notepad++ *(broken Markdown preview plugins)*, Obsidian *(closed-source/Electron)*, Joplin *(opaque SQLite DB/sync overwrites)* | Plain UTF-8 `.md` files you own with atomic writes, live split Markdown preview, `[[wiki links]]`, `#tags`, `Ctrl+P` switcher, external-change conflict warning, HTML export, checklists, and reusable snippets. |
| **Drop** (`hb_drop.exe`) | LocalSend *(VLAN/overwrite quirks)*, PairDrop *(WebRTC/NAT/tab-sleep drops)*, Warpinator *(multi-GB failure/folder resets)*, cloud-upload link sites | Zero-account LAN-only TCP transfer with manual IP + UDP discovery, LAN-first adapter sorting, Windows CNG **AES-256-GCM (`HBD3`)** encryption, `.part` resume, conflict policies (`Skip`/`Auto-Rename`/`Overwrite`), QR pairing, and `Ctrl+V` clipboard image beaming. |
| **Capture** (`hb_capture.exe`) | ShareX *(scope creep, dense menus, editor quirks, recent UI/AI backlash)*, Greenshot *(semi-abandoned)*, Snagit *(paid)*, Windows Snipping Tool *(Copilot bloat)* | Instant portable snip -> annotate -> redact (`Arrow`, `Box`, `Highlight`, `Step Pins`, `Text`, `Pixelate`, `Blur`, `Pin Top`) with zero cloud traps or `.NET` overhead. |
| **View** (`hb_view.exe`) | Windows Photos *(slow/OneDrive/AI)*, IrfanView & FastStone Viewer *(closed-source / commercially paid / 1990s UI)*, ImageGlass *(.NET folder-scan lag)*, Nomacs *(maintenance struggles)* | Instant native C++20 viewer with EXIF auto-orient, async folder indexing, cancellable prev/next prefetch, side-by-side Compare, Info panel, and 1-click handoff to `hb_convert`. |
| **Net** (`hb_net.exe`) | Angry IP Scanner *(Java runtime)*, Advanced IP Scanner *(installer bloat/bundles)*, Fing Desktop *(account/upsell)*, Sysinternals TCPView, NirSoft network tools | Zero-dependency, zero-admin offline LAN scanner (`ARP` + `ICMP`), built-in IEEE OUI vendor lookup, multi-threaded TCP port probe, live ping latency sparkline, on-demand active connections (`TCP`/`UDP` + PID/process), DNS lookup, and Wake-on-LAN - with no background daemon or telemetry. |
| **Deck** (`hb_deck.exe`) | Termius *(paywalled sync/SSH)*, MobaXterm *(12-session free cap)*, mRemoteNG *(stagnant)*, Tabby *(heavy Electron)* | Plain-text Git-friendly homelab & multi-project launcher delegating terminals to `wt.exe`/OpenSSH, with 1-click SSH/RDP/Web/SMB/Folder/Term/WoL, live TCP/ICMP health checks, SSH config & `hb_net` CSV import, and copyable snippets. |
| **Log** (`hb_log.exe`) | BareTail *(2006 abandonware)*, Notepad++/VS Code *(choke on multi-GB logs)*, glogg/klogg *(Qt-heavy)* | Non-locking streaming reader for multi-GB logs on minimal RAM, live `Tail` with rotation detection, substring/regex filter, color severity highlights, bookmarks, and automatic JSON-line pretty-print inspector. |
| **Serial** (`hb_serial.exe`) | PuTTY *(no timestamps/hex/auto-reconnect)*, Tera Term *(dated UI)* | Modern Win32 COM/serial console with SetupAPI friendly names, **automatic reconnect** on USB unplug/reboot, TX/RX timestamps, ASCII/Hex/Split views, DTR/RTS toggles, session logging, and saved quick macros. |

## Suite Apps (`v0.1.0-alpha.7`)

0. **HazardBytes Toolbox** (`apps/toolbox` - `hb_toolbox.exe`)
   - 3x4 11-app launcher & verified downloader (+ slot #12 **Custom & Recommended**) with **atomic `MoveFileExW` replacement**, **strict SHA-256 enforcement** against `SHA256SUMS.txt` (with `VERIFIED` / `MISMATCH` badges), **unified global `Update All` progress bar**, offline USB/LAN repo support, **Check Updates**, one-click **Export USB Kit...**, **Run Once (Zero-Trace)** ephemeral launcher, built-in **Quick Run (No Install)** 1-time actions (Cleanup, Folder Scan, Startup Audit, File Triage), and a **Recommended & Custom** tab that auto-detects, launches, pins, locates portable copies, and offers 1-click WinGet installs for 14 curated companion apps we deliberately don't replace.
1. **HazardBytes Sweep** (`apps/sweep` - `hb_sweep.exe` / `hb_sweep_cli.exe`)
   - All-in-one on-demand file, storage, cleanup, and offline security triage utility:
     - **Explorer & Treemap** - Read-only NTFS MFT scanner (when elevated) with parallel `FindFirstFileExW` fallback, `Alloc Size` (`GetCompressedFileSizeW`) toggle, **OneDrive cloud-placeholder guard** (reports `0` local bytes, never triggers downloads), squarified treemap with hover tooltips & right-click menu, and folder snapshot save/diff (`Save Snap` / `Diff Snap`).
     - **Top & Stale Files** - Largest files with age filtering (`> 90 days`, `> 180 days`, `> 1 year`).
     - **File Types** - Extension breakdown by category and total size.
     - **Duplicates** - 3-stage duplicate finder (size -> 4 KB head/tail hash -> streaming SHA-256) with **NTFS hardlink deduplication**, cloud-placeholder skipping, `Exclusions...` filter, and batch selection (`Keep Newest` / `Oldest` / `Shortest` + `Recycle Selected`).
     - **Cleanup** - Safe, preview-first cache & temp cleaner (Windows Temp, Crash Dumps, `thumbcache_*`, GPU shader caches, cache-only browser caches, optional dev caches, Recycle Bin) with **top-25 file preview modal** and **`Scan Dev / Empty`** (`node_modules`, `__pycache__`, `.vs`, `target`, `dist`, `build`, empty folders).
     - **Startup & Autorun Auditor** - Inspects Registry `Run`/`RunOnce`, Startup folders, and Scheduled Tasks with offline Authenticode (`WinVerifyTrust`) verification, missing/suspicious target flags, **Hide Microsoft Signed** filter, **`Save Baseline` / `Diff Baseline` / `Export CSV`**, and `StartupApproved` Enable/Disable toggles (synced with Task Manager).
     - **Installed Apps** - Enumerates installed software and estimated sizes.
     - **Offline File Triage** - On-demand SHA-256 + offline Authenticode / Windows catalog signature check (never uploads files).
2. **HazardBytes PDF** (`apps/pdf_reader` - `hb_pdf.exe` + `pdfium.dll`)
   - Fast PDFium-backed (Apache-2.0) viewer & construction-document markup tool: high-DPI copy/paste detail sections, stamps, comments, editable text boxes, highlights, boxes, arrows, **Callout** leader arrows, scalloped revision clouds, freehand ink, `Shift` 45° ortho snap, preset architectural/engineering scales (`1/8"=1'`..`1:100`), calibrated **Measure**, **Area/Perimeter** polygon takeoff, numbered **Count Pins**, AEC **Tool Chest** presets, 40-step Undo/Redo, **Sheet: Std / Dim / Blueprint** display filter, **Pin Page / Flip (`Tab`) / Split / Red-Blue Diff**, external **Compare...**, **Flatten** submittal export (`FPDFPage_Flatten`), **Pages** organizer (Extract/Merge), PNG export, full-document search, **`Thumbs`** sidebar tab, embedded + custom `.hbmarks` bookmarks, **Markups** sidebar filter + **Export CSV (with `Sheet` & `SUMMARY`) / MD**, background `page ± 1` prefetch, and non-locking on-disk change watcher with **Reload**.
3. **HazardBytes Convert** (`apps/convert` - `hb_convert.exe`)
   - Offline multi-threaded batch image resizer, compressor & format converter (JPG/PNG/BMP) with a FastStone-inspired 3-tab options strip: **Resize & Format** (`Longest Edge`, `Percentage`, `Fit Box`, `Exact Stretch`, `No Upscale`, saved `Preset` dropdown, **auto-EXIF orientation** + full GPS/EXIF stripping, **Target Max File Size** binary search `<= 500 KB`..`<= 5 MB`, 5×7 **Field Stamp**), **Batch Rename** (`Find`/`Replace`, `{name}`/`{w}`/`{h}`/`{seq}`/`{date}` tokens, `Start #`, **Rename Only** mode, live `Original -> New` queue preview), and **Adjust & Output** (`Rotate`, `Flip H/V`, `Grayscale`, `Bright`/`Contrast`, `Keep Subfolders`, `If exists` conflict policy, `Keep Date`). Also includes recursive folder drop, clickable Before/After preview with estimated output size, and zero-dependency **Image-to-PDF** combine (`Export PDF...`).
4. **HazardBytes Pad** (`apps/pad` - `hb_pad.exe`)
   - Offline plain-text/Markdown notes & reusable RFI / punch-list / field-verification snippets with **atomic auto-save** (`MoveFileExW`), **global content search**, split live Markdown preview, `[[wiki links]]`, `Ctrl+P` quick switcher, external-change reload guard, HTML export, interactive **Checklists** panel, and **Pin Top** (`Always on Top`).
5. **HazardBytes Drop** (`apps/drop` - `hb_drop.exe`)
   - Zero-account LAN-only TCP file & clipboard transfer with **AES-256-GCM transport encryption (`HBD3`)**, **LAN-first adapter picker**, **UDP peer discovery** (`45891`), PIN + SHA-256 verification, **HBD2/HBD3 `.part` resume**, **Pause/Resume**, conflict policies (`Skip Identical`, `Auto-Rename`, `Overwrite`), **saved favorite peers**, QR pairing card, **Send Clipboard Image (`Ctrl+V`)**, and live sender/receiver progress.
6. **HazardBytes Capture** (`apps/capture` - `hb_capture.exe`)
   - Lightweight offline screenshot snip, annotate & redact tool: **Region Snip / Full Screen / Delay (`0s`/`2s`/`5s`)**, **From Clipboard**, **Arrow / Box / Highlight / Numbered Step Pins / Text**, **Pixelate & Box-Blur redaction**, **Pin Top**, Undo/Redo, and 1-click Copy or Save PNG.
7. **HazardBytes View** (`apps/view` - `hb_view.exe`)
   - Instant native C++20 image viewer: **async sibling folder indexing**, **zero-lag cancellable prefetching**, EXIF auto-orient, zoom/pan, **Rotate / Flip**, side-by-side **Compare**, **Info** metadata panel, Recycle Bin integration, and 1-click handoff to `hb_convert.exe`.
8. **HazardBytes Net** (`apps/net` - `hb_net.exe`)
   - Offline LAN scanner, port probe & network diagnostics: **ARP + ICMP subnet sweep** with **built-in IEEE OUI vendor lookup** & optional reverse DNS, multi-threaded **TCP port probe** with service presets, **live Ping Monitor** with `ImDrawList` latency sparkline & loss/jitter KPIs, on-demand **Active Connections** (`TCP`/`UDP` mapped to PID/process name), **Forward/Reverse DNS lookup**, **Wake-on-LAN** magic packet sender, and CSV export.
9. **HazardBytes Deck** (`apps/deck` - `hb_deck.exe`)
   - Homelab & multi-project control deck stored in Git-friendly `deck.ini`: grouped entries with 1-click **SSH** (`wt.exe`/OpenSSH), **RDP**, **Web**, **SMB**, **Folder**, **Term**, and **Wake-on-LAN**, live TCP/ICMP health checks, `~/.ssh/config` & `hb_net` CSV import, notes, and copyable command snippets.
10. **HazardBytes Log** (`apps/log` - `hb_log.exe`)
   - Non-locking streaming reader for multi-GB log files: live **Tail** with rotation detection, virtualized `ImGuiListClipper` view, substring/regex filter, color severity rules (`ERROR`/`WARN`/`INFO`/`DEBUG`), bookmarks, jump-to-line, and automatic **JSON-line pretty-print inspector**.
11. **HazardBytes Serial** (`apps/serial` - `hb_serial.exe`)
   - Modern Win32 COM/serial console: SetupAPI USB-serial discovery, **auto-reconnect** after unplug/board reboot, DTR/RTS controls, TX/RX timestamps, **ASCII / HEX / Split** views, command history, session log export, and persisted quick macros.

*Anything requiring a 24/7 resident background service remains separate from Sweep.*

## What HazardBytes Deliberately Does NOT Replace

HazardBytes focuses on gaps left by bloated, predatory, subscription-gated, or abandoned desktop utilities. Where existing free, lightweight tools already excel, we deliberately recommend using them — and **all 14 are curated in Toolbox's `Recommended & Custom` tab** (auto-detect, launch, locate portable `.exe`, pin, website, and 1-click WinGet install):

- **File Archivers (`7-Zip`)** - Already tiny, native, open-source, commercially free, and battle-tested across 30+ archive formats.
- **Hex Editors (`HxD` / `ImHex`)** - Already fast, native, and commercially free (with `ImHex` covering deep binary reverse engineering).
- **Instant NTFS Filename Search (`Everything` by voidtools)** - Unmatched indexing speed and memory footprint on Windows.
- **Terminals, SFTP & Dev Utilities (`Windows Terminal`, `WinSCP`, `DevToys`, `HeidiSQL`, `Bruno`)** - High-quality, free, open-source tools for homelabs and multi-project dev.
- **Password Managers, Sync & Mesh VPN (`KeePassXC`, `Syncthing`, `Tailscale`)** - Independently audited, mature tools we don't reinvent.
- **Media Players & Video Transcoders (`mpv`, `LosslessCut`, `FFmpeg`)** - Mature, codec-complete open-source projects already own this space.
- **24/7 Resident Antivirus / Background Security Daemons** - Rely on built-in Windows Defender alongside `hb_sweep`'s on-demand offline file triage; HazardBytes stays focused on on-demand tools with 0% background footprint.

## Accessibility Roadmap

Planned suite-wide accessibility upgrades across Windows and future Android ports:

- **High-Contrast Theme Mode** — Dedicated WCAG AAA high-contrast dark and light palettes alongside Machined Carbon and Warm Vellum.
- **UI Zoom / Font Scaling (`100%–175%`)** — Independent user zoom multiplier on top of per-monitor HiDPI scaling so text, tables, and buttons stay legible on any screen.
- **Full Keyboard Navigation & Visible Focus Rings** — Complete `Tab` / arrow / `Enter` traversal with crisp Hazard Amber focus indicators across every toolbar, modal, and data table.
- **Colorblind-Safe Indicators** — Pair every color-coded status (signed/unsigned, diff red/blue, pass/warn/error, category treemap) with explicit text labels, icons, or hatch patterns.
- **Reduced Motion / Zero-Flicker Mode** — Instant state transitions and optional dimmed/inverted reading filters for bright PDF sheets and eye-strain reduction.
- **Screen-Reader & UI Automation Support** — Expose native accessible names, roles, and states via Windows UI Automation (UIA) and Android TalkBack.

## Portable Mode Contract

HazardBytes apps are designed for locked-down and offline PCs:

- **Zero Registry writes** during normal read-only scanning (Registry is only touched if you explicitly toggle a Startup item via Windows' standard `StartupApproved` key).
- **No admin requirement** for normal operation.
- **Portable mode** activates automatically when either:
  - `.portable`, `portable.txt`, or `portable.flag` sits next to the executable, or
  - `--portable` is passed on the command line.
- In portable mode, settings and caches live under `<exe_dir>/config`. Otherwise, they live under `%APPDATA%/HazardBytes/<app_name>`.

## Downloads

Download standalone, zero-dependency portable Windows executables and `SHA256SUMS.txt` from [GitHub Releases](https://github.com/JustinANelson/HazardBytes/releases/latest):

- `hb_toolbox.exe`
- `hb_sweep.exe` & `hb_sweep_cli.exe`
- `hb_pdf.exe` & `pdfium.dll` (keep together in the same folder)
- `hb_convert.exe`
- `hb_pad.exe`
- `hb_drop.exe`
- `hb_capture.exe`
- `hb_view.exe`
- `hb_net.exe`
- `hb_deck.exe`
- `hb_log.exe`
- `hb_serial.exe`
- `SHA256SUMS.txt`

## Build (Windows / MinGW-W64 + Ninja)

```powershell
cmake --preset portable-release
cmake --build --preset portable-release
ctest --test-dir build/portable-release --output-on-failure
.\build\portable-release\apps\toolbox\hb_toolbox.exe --portable
.\build\portable-release\apps\sweep\hb_sweep.exe --portable
.\build\portable-release\apps\sweep\hb_sweep_cli.exe --portable --startup
.\build\portable-release\apps\pdf_reader\hb_pdf.exe --portable
.\build\portable-release\apps\convert\hb_convert.exe --portable
.\build\portable-release\apps\pad\hb_pad.exe --portable
.\build\portable-release\apps\drop\hb_drop.exe --portable
.\build\portable-release\apps\capture\hb_capture.exe --portable
.\build\portable-release\apps\view\hb_view.exe --portable
.\build\portable-release\apps\net\hb_net.exe --portable
.\build\portable-release\apps\deck\hb_deck.exe --portable
.\build\portable-release\apps\log\hb_log.exe --portable
.\build\portable-release\apps\serial\hb_serial.exe --portable
```

## License

Licensed under the [MIT License](LICENSE).
