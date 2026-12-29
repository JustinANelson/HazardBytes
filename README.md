# HazardBytes

Free, open-source, fast, low-memory utilities built in C++20 for Windows first, then Android.

All 7 standalone apps share a unified **Machined Carbon + Hazard Amber** (Dark) and low-glare **Warm Vellum** (Light) UI, with Segoe UI Regular/Bold + Consolas Monospace typography, responsive wrapping toolbars, and zero external runtime installers (only `hb_pdf.exe` ships with its companion Apache-2.0 `pdfium.dll`).

## Suite Apps (`v0.1.0-alpha.4`)

0. **HazardBytes Toolbox** (`apps/toolbox` - `hb_toolbox.exe`)
   - 2-column 6-app launcher & verified downloader with **atomic `MoveFileExW` replacement**, **strict SHA-256 enforcement** against `SHA256SUMS.txt`, offline USB/LAN repo support, **Check Updates** (GitHub latest release check), one-click **Export USB Kit...** (bundles Toolbox, ready suite executables, `pdfium.dll`, and `portable.flag`), **Run Once (Zero-Trace)** ephemeral launcher, and built-in **Quick Run (No Install)** 1-time actions (Cleanup, Folder Scan, Startup Audit, File Triage).
1. **HazardBytes Sweep** (`apps/sweep` - `hb_sweep.exe` / `hb_sweep_cli.exe`)
   - All-in-one on-demand file, storage, cleanup, and offline security triage utility:
     - **Explorer & Treemap** - Read-only NTFS MFT scanner (when elevated) with parallel `FindFirstFileExW` fallback, **OneDrive cloud-placeholder guard** (reports `0` local bytes, never triggers downloads), squarified treemap, and folder snapshot save/diff (`Save Snap` / `Diff Snap`).
     - **Top & Stale Files** - Largest files with age filtering (`> 90 days`, `> 180 days`, `> 1 year`).
     - **File Types** - Extension breakdown by category and total size.
     - **Duplicates** - 3-stage duplicate finder (size -> 4 KB head/tail hash -> streaming SHA-256) with **NTFS hardlink deduplication** and cloud-placeholder skipping.
     - **Cleanup** - Safe, preview-first cache & temp cleaner (Windows Temp, Crash Dumps, `thumbcache_*`, GPU shader caches, cache-only browser caches, optional dev caches, Recycle Bin).
     - **Startup & Autorun Auditor** - Inspects Registry `Run`/`RunOnce`, Startup folders, and Scheduled Tasks with offline Authenticode verification, missing/suspicious target flags, **Hide Microsoft Signed** filter, and `StartupApproved` Enable/Disable toggles (synced with Task Manager).
     - **Installed Apps** - Enumerates installed software and estimated sizes.
     - **Offline File Triage** - On-demand SHA-256 + offline Authenticode / Windows catalog signature check (never uploads files).
2. **HazardBytes PDF** (`apps/pdf_reader` - `hb_pdf.exe` + `pdfium.dll`)
   - Fast PDFium-backed (Apache-2.0) viewer & construction-document markup tool: high-DPI copy/paste detail sections, stamps, comments, editable text boxes, highlights, boxes, arrows, scalloped revision clouds, freehand ink, calibrated **Measure**, **Area/Perimeter** polygon takeoff, numbered **Count Pins**, **Pin Page / Flip (`Tab`) / Split / Red-Blue Diff**, external **Compare...**, **Pages** organizer (Extract/Merge), PNG export, full-document search, embedded + custom `.hbmarks` bookmarks, **Markups** sidebar filter + **Export CSV / MD**, and non-locking on-disk change watcher with **Reload**.
3. **HazardBytes Convert** (`apps/convert` - `hb_convert.exe`)
   - Offline batch image resizer, compressor & format converter (JPG/PNG/BMP): **auto-applies JPEG EXIF orientation** upright before stripping all GPS/EXIF metadata, **Target Max File Size** binary search (`<= 500 KB` to `<= 5 MB`), and optional timestamp preservation (`Keep Date`).
4. **HazardBytes Calc** (`apps/calc` - `hb_calc.exe`)
   - Construction & trades calculator: feet-inch-fraction evaluator with **shorthand input** (`14 7 3/8`, `14 7`, `14.7.3/8`), **`1/64"`** precision with visible rounding **delta**, tape history, **Concrete** (rectangular slab & **Sonotube / Cylinder piers**), **Lumber** (board feet), **Stairs & Slope**, and **Units**.
5. **HazardBytes Pad** (`apps/pad` - `hb_pad.exe`)
   - Offline plain-text/Markdown notes & reusable RFI / punch-list / field-verification snippets with **atomic auto-save** (`MoveFileExW`), **global content search**, interactive **Checklists** panel, and **Pin Top** (`Always on Top`).
6. **HazardBytes Drop** (`apps/drop` - `hb_drop.exe`)
   - Zero-account LAN-only TCP file & clipboard transfer with **LAN-first adapter picker**, **UDP peer discovery** (`45891`), PIN + SHA-256 verification, **Send Files... / Send Folder...** async batch queue with live progress/cancel, and **Skip identical files**.

*Anything requiring a 24/7 resident background service remains separate from Sweep.*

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
- `hb_calc.exe`
- `hb_pad.exe`
- `hb_drop.exe`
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
.\build\portable-release\apps\calc\hb_calc.exe --portable
.\build\portable-release\apps\pad\hb_pad.exe --portable
.\build\portable-release\apps\drop\hb_drop.exe --portable
```

## License

Licensed under the [MIT License](LICENSE).
