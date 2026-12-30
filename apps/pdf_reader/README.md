# HazardBytes PDF

Fast, lightweight, offline PDF viewer and **construction-document markup tool** powered by **PDFium (Apache-2.0)** and `hb_ui` (SDL3 + Dear ImGui).

## Features

- **Copy & Paste Sections Over Drawings** — Drag a high-DPI snapshot box over any detail, press `Ctrl+V` (or **Paste Section**), then drag and resize it right over the same or another sheet. Pasted sections save as standard stamp annotations.
- **Comments & Redline Annotations** — Sticky-note comments, translucent highlights, redline boxes, arrows, and freehand ink.
- **Standard PDF Annotations** — **Save** writes every markup as a real annotation (Square, Line, Polygon, Ink, FreeText, Highlight, Stamp and so on), so other PDF editors can select, move and reply to them. Reopen the file here and they are editable again, including changes made elsewhere. Annotations created by other programs are shown and preserved, but not editable here. In encrypted PDFs, shapes are saved as stamps and comments have no pop-up window, so other editors may not be able to edit them. Which edits are possible elsewhere depends on the program; PDFgear, for example, cannot edit clouds.
- **Flatten** — Burns all markups permanently into the page for submittals.
- **Add Text** — Movable, editable text boxes with configurable size and color.
- **Fast Search** — Full-document search with clickable snippet list, Next/Prev match jumping, and on-page highlight boxes.
- **Bookmarks** — Reads existing PDF outlines and lets you create/delete custom sheet bookmarks (auto-saved to `<file>.hbmarks`).
- **Portable Mode** — Zero registry writes and zero installers; ship `hb_pdf.exe` alongside `pdfium.dll` (Apache-2.0).
