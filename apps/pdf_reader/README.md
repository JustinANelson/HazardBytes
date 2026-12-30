# HazardBytes PDF

Fast, lightweight, offline PDF viewer and **construction-document markup tool** powered by **PDFium (Apache-2.0)** and `hb_ui` (SDL3 + Dear ImGui).

## Features

- **Copy & Paste Sections Over Drawings** — Drag a high-DPI snapshot box over any detail, press `Ctrl+V` (or **Paste Section**), then drag and resize it right over the same or another sheet. Pasted sections save as standard stamp annotations.
- **Comments & Redline Annotations** — Sticky-note comments, translucent highlights, redline boxes, arrows, and freehand ink.
- **Standard PDF Annotations** — **Save** writes every markup as a real annotation (Square, Line, Polygon, Ink, FreeText, Highlight, Stamp and so on), so other PDF editors can select, move and reply to them. Reopen the file here and they are editable again, including changes made elsewhere. Annotations created by other programs are shown and preserved, but not editable here. In encrypted PDFs, shapes are saved as stamps and comments have no pop-up window, so other editors may not be able to edit them. Which edits are possible elsewhere depends on the program; PDFgear, for example, cannot edit clouds.
- **Safe Saving** (`Ctrl+S`, `Ctrl+Shift+S` for Save as) — the first save asks for a name and leaves the original unchanged; you then carry on in that copy and `Ctrl+S` simply saves. A file that already holds HazardBytes markups is saved in place. If another program changed the file, saving waits until you click **Reload**, which keeps your markups. Closing or opening another file with unsaved markups asks first.
- **Crash Recovery** — unsaved markups are copied to the settings folder about every five seconds while you work, and offered again if the app did not close normally. The copy is deleted once you save or choose not to.
- **Recent Files** — listed on the start screen and under **More**, and reopened at the same page and zoom. The list stays on your computer and can be cleared.
- **Tool Chest** — ready-made review markups (a tool with its color and size). Add your own, remove the ones you do not need; they are remembered.
- **Export or Copy the View** — save exactly what is on screen (including two sheets side by side, with markups) as a PDF at sheet size, or copy it as a picture with `Ctrl+Shift+C`. Both are in the **More** menu and in the right-click menu of the sheet. The PDF is cropped: the rest of the sheet stays in the file, hidden.
- **Flatten** (More > Save flattened copy) — Burns all markups permanently into the page for submittals.
- **Add Text** — Movable, editable text boxes with configurable size and color.
- **Zoom & Fit** — **Fit Page** and **Fit Width** (which follow the window size), **Zoom Area** (`Z`), a zoom menu with typed percentages, and zoom up to 3200% with `Ctrl`+wheel. Large sheets stay sharp at any zoom.
- **Named Counts** — keep several takeoff counts at once, each with its own name, colour, numbering and total. Totals are included in the CSV and Markdown exports.
- **Side by Side** — any two sheets of the same PDF next to each other, moving together or separately. Right-click a sheet in Bookmarks, Search or Thumbs, or pick each side from a list you can type in.
- **Sheet Links** — references such as `3/M5.01` or a detail bubble are found automatically and become clickable, as are links already in the file. **Back** (`Alt+Left`) returns to where you were. Needs searchable text; sheet numbers come from the outline, page labels or title blocks.
- **Page Scrolling** — the wheel or `Up`/`Down` scrolls and then turns the page, `Left`/`Right` change sheets in place, `Home`/`End` jump to the first and last. Turn off **More > Mouse wheel scrolls** to make the wheel zoom instead.
- **Fast Search** — Sheet text is read once in the background, so searching a large set is instant. Results are grouped by sheet with a clickable snippet list, Next/Prev match jumping, and on-page highlight boxes.
- **Bookmarks** — Reads existing PDF outlines and lets you create/delete custom sheet bookmarks (auto-saved to `<file>.hbmarks`).
- **Portable Mode** — Zero registry writes and zero installers; ship `hb_pdf.exe` alongside `pdfium.dll` (Apache-2.0).
