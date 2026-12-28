# HazardBytes PDF

Fast, lightweight, offline PDF viewer and **construction-document markup tool** powered by **PDFium (Apache-2.0)** and `hb_ui` (SDL3 + Dear ImGui).

## Features

- **Copy & Paste Sections Over Drawings** — Drag a high-DPI snapshot box over any detail, press `Ctrl+V` (or **Paste Section**), then drag and resize it right over the same or another sheet. Everything bakes cleanly into the saved PDF.
- **Comments & Redline Annotations** — Sticky-note comments, translucent highlights, redline boxes, arrows, and freehand ink.
- **Add Text** — Movable, editable text boxes with configurable size and color.
- **Fast Search** — Full-document search with clickable snippet list, Next/Prev match jumping, and on-page highlight boxes.
- **Bookmarks** — Reads existing PDF outlines and lets you create/delete custom sheet bookmarks (auto-saved to `<file>.hbmarks`).
- **Portable Mode** — Zero registry writes and zero installers; ship `hb_pdf.exe` alongside `pdfium.dll` (Apache-2.0).
