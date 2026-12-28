# HazardBytes

Free, open-source, fast, low-memory utilities built in C++20 for Windows first, then Android.

## Suite Roadmap

0. **HazardBytes Toolbox** (`apps/toolbox` — `hb_toolbox.exe`)
   - Portable launcher, SHA-256-verified downloader (WinHTTP + offline USB/LAN repo support), **Run Once (Zero-Trace)** ephemeral launcher (stages to `%TEMP%` with `--portable` and wipes on exit), and built-in **Quick Run (No Install)** 1-time actions (Quick Cleanup, Quick Folder Scan, Quick Startup Audit, Quick File Triage).
1. **HazardBytes Sweep** (`apps/sweep` — `hb_sweep.exe` / `hb_sweep_cli.exe`)
   - All-in-one on-demand file, storage, cleanup, and offline security triage utility:
     - **Explorer & Treemap** — Read-only NTFS MFT scanner (when elevated) with automatic parallel `FindFirstFileExW` fallback, squarified treemap, and virtualized sortable folder table.
     - **Top & Stale Files** — Largest files with age filtering (`> 90 days`, `> 180 days`, `> 1 year`).
     - **File Types** — Extension breakdown by category and total size.
     - **Duplicates** — Safe 3-stage duplicate finder (size → 4 KB head/tail hash → streaming SHA-256).
     - **Cleanup** — Safe, preview-first cache & temp cleaner (Windows Temp, Crash Dumps, `thumbcache_*`, GPU shader caches, cache-only browser caches, optional dev caches, Recycle Bin).
     - **Startup & Autorun Auditor** — Inspects Registry `Run`/`RunOnce`, Startup folders, and non-Microsoft Scheduled Tasks with offline Authenticode verification, missing/suspicious target flags, and non-destructive `StartupApproved` Enable/Disable toggles (synced with Task Manager).
     - **Offline File Triage** — On-demand SHA-256 + offline Authenticode / Windows catalog signature check (never uploads files).
2. **HazardBytes PDF** (`apps/pdf_reader` — `hb_pdf.exe`)
   - Fast PDFium-backed (Apache-2.0) viewer & construction-document markup tool: copy/paste high-DPI detail sections over drawings, comments, editable text boxes, highlights, boxes, arrows, freehand ink, full-document search, and embedded + custom sheet bookmarks (`.hbmarks`).

*Anything requiring a 24/7 resident background service remains separate from Sweep.*

## Portable Mode Contract

HazardBytes apps are designed for locked-down and offline PCs:

- **Zero Registry writes** during normal read-only scanning (Registry is only touched if you explicitly toggle a Startup item via Windows' standard `StartupApproved` key).
- **No admin requirement** for normal operation.
- **Portable mode** activates automatically when either:
  - `.portable` or `portable.txt` sits next to the executable, or
  - `--portable` is passed on the command line.
- In portable mode, settings and caches live under `<exe_dir>/config`. Otherwise, they live under `%APPDATA%/HazardBytes/<app_name>`.

## Downloads

Download standalone, zero-dependency portable Windows executables (`hb_toolbox.exe`, `hb_sweep.exe`, `hb_sweep_cli.exe`) and `SHA256SUMS.txt` from [GitHub Releases](https://github.com/JustinANelson/HazardBytes/releases/latest).

## Build (Windows / MinGW-W64 + Ninja)

```powershell
cmake --preset portable-release
cmake --build --preset portable-release
ctest --test-dir build/portable-release --output-on-failure
.\build\portable-release\apps\toolbox\hb_toolbox.exe --portable
.\build\portable-release\apps\sweep\hb_sweep.exe --portable
.\build\portable-release\apps\sweep\hb_sweep_cli.exe --portable --startup
```

## License

Licensed under the [MIT License](LICENSE).
