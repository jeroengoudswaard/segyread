# CLAUDE.md

Guidance for Claude (and other AI assistants) working on this repository:
TraceLab, a native Qt6 C++ 2D SEG-Y viewer and QC tool for a geophysicist
user. **2D only, simpler is better** — 3D interpretation is out of scope
(that is what Petrel is for).

- `native/README.md` — the design record: every feature, why it is built
  the way it is, what was verified and how. **Update it with every change
  under `native/`**, proactively.
- `COPILOT.md` — the numbered wishlist (items 1–38) with decisions and
  status. Add new ideas there; mark them done with a date.
- This file — how to work here, plus the open observations from the
  performance and UX passes (November 2026).

## Ground rules

- **Performance first.** The app must never feel sluggish. Bound work by
  screen pixels, not file size; run anything substantial in a background
  task (`MainWindow::runBackgroundTask`); never read every trace header on
  the UI thread. Check large-file behaviour with the profiler (below).
- **No PRs, no `v*` tags, no manual workflow runs until December 2026**
  (GitHub Actions storage is exhausted). Plain pushes to `main` are fine;
  `release-windows.yml` only runs on tags, PRs and manual dispatch.
- **Never edit sources with PowerShell `Get-Content`/`Set-Content`** (PS 5.1
  corrupts UTF-8). Use the Edit tool or a Python script with
  `encoding='utf-8', newline='\n'`.
- **Keep `viewer_qt.cpp` pure ASCII.** MSVC builds without `/utf-8`, so a
  literal `·` or `–` in a narrow string turns into mojibake. Write
  `"\xc2\xb7"` / `"\xe2\x80\x93"` escapes. Beware: bash heredocs in this
  environment turn `\\n` and `\\x..` into real characters — write Python
  edit scripts with the Write tool instead.
- **Only stage `native/` (and `COPILOT.md`/`CLAUDE.md`).** The user's own
  files (`.claude/`, `.vscode/`, release zips) are sometimes already staged;
  check `git status` before committing so they don't get swept in.
- Commit messages end with the `Co-Authored-By` line from the session's
  attribution reminder. The user writes Dutch, answers in English are fine.

## Build, test, run

- Build: `cmake --build native/build-windows --config Release -- -m`
  (MSVC, Qt 6.11 from vcpkg at `C:\Users\Jeroen\Dev\vcpkg`).
- Tests: `native/build-windows/Release/segytest.exe` (88k checks; keep at 0
  failures). Benchmarks: `segybench.exe` (`segybench spectral`).
- If `segyviewer.exe` is running the link fails; rename the locked exe
  (`segyviewer.oldHHMMSS.exe`) and rebuild.
- Test data: `PARAGON_DEGHOST_12.5M_..._STACK.SGY` (15082 traces, 2501
  samples, IBM float, repo root), `Seismic.sgy`,
  `C:\Users\Jeroen\ODData\F3_Demo_Start\Seismics\Prestack_seismic.sgy`.
  Large-file tests: `C:\Users\Jeroen\segy_perf\paragon_x40.sgy` (6 GB,
  603k traces; PARAGON tiled 40×) and `paragon_x10.sgy` (1.5 GB).
- **Profiler:** set `SEGYREAD_PROFILE=<file>`; it logs loads, background
  tasks, paint stages ≥ 5 ms and every UI-thread stall ≥ 50 ms with the
  action that caused it (a modal dialog counts as one long event).
- **Screenshot verification** (no built-in automation): a temporary hook in
  `main()` (env `SEGYREAD_DEBUG_ACTION="Action text|!accept|!open:path|!dump:file"`,
  `SEGYREAD_DEBUG_STEP_MS`) triggers menu actions by text, accepts modal
  dialogs, opens files and dumps the menu tree; plus PowerShell
  `PrintWindow` capture scripts. **Remove the hook before committing.**
  Popup menus can't be captured; synthetic clicks don't reach modal dialogs.
- Settings live in `~/.segyread_settings` (INI, keys under `[General]`,
  e.g. `uiTheme=windowsGrey`). Back it up before tests that change it.
- Local portable package: see "Packaging" below.

## Architecture in one paragraph

Qt-free core libraries (`segycore`: SEG-Y format/mmap/decode/select/writer;
`segyviewercore`: renderer, pyramid loader, chrome, analysis, FFT, IIR
filters, horizons, depth conversion, trace-header definitions) are covered
by `segytest`. The Qt shell is `native/viewer/qt/viewer_qt.{h,cpp}` (one
large file), icons in `viewer_qt_icons.*`, themes in `theme.*`. Datasets are
`shared_ptr<Dataset>` in a pool; computed results are written as float32
SEG-Y to `%TEMP%\segyread_scratch` with `streamTraces`/
`segy::writeSegyFileChunked` (chunked, never the whole output in RAM) and
loaded back. The time/depth domain flag rides along in the processing
history (`DOMAIN: DEPTH`).

## UI conventions (from the UX pass)

- **One zoom model everywhere** (seismic and every `ZoomableChart`): wheel
  at the cursor (one gesture = one history step), left-drag rectangle
  zooms on release, double-click = previous zoom, right-click = Previous
  Zoom / Full View / Axis Ranges…, middle-drag pans, Backspace / Home (R).
  Don't add per-window zoom buttons again.
- **Menus**: File, View, Analysis, Processing, Horizons, Window, Help. No
  placeholder items that do nothing, and no item that only repeats a
  gesture or another control. How the seismic looks lives in one place,
  Display Parameters (mode, colour map, wiggle, gain, clip, AGC, polarity,
  scale bar); preferences that are set once go to Preferences. Ellipsis only when a dialog asks for
  input first. Analyses open their result directly; parameters live in the
  result window.
- **Words**: tooltips "Name: what it does"; re-run buttons "Recompute";
  labels without colons; trace numbers shown to users are 1-based; status
  and info lines separate parts with " · ".
- **Colours**: write UI colours in the dark palette and pass them through
  `themed()` (style sheets) / `tc()` (painted `QColor`s) from `theme.h`, or
  use the `ThemedColor` constants (`kAccentColor`, …). Data colours
  (seismic, curves, horizons) are never themed. Windows Grey = native
  `windows11` style + Windows 11 light palette; the theme is read once at
  startup (View › Theme restarts the app).
- Icons: Tabler Icons SVGs rendered at 24/48/72 px (`renderSvgIcon`).

## Packaging (local zip)

vcpkg's Qt has no `windeployqt`. A working portable folder is: `TraceLab.exe`
(= `segyviewer.exe`) + every `*.dll` from `native/build-windows/Release` +
`platforms/qwindows.dll` + `styles/qmodernwindowsstyle.dll` (from
`vcpkg/installed/x64-windows/Qt6/plugins/styles`, needed for Windows Grey) +
the MSVC runtime DLLs (`vcruntime140.dll`, `vcruntime140_1.dll`,
`msvcp140*.dll` from `VC/Redist/MSVC/<ver>/x64/Microsoft.VC145.CRT`, and
`vcomp140.dll` from `Microsoft.VC145.OpenMP` -- OpenZGY uses OpenMP) +
`native/packaging/README-windows.txt` as `README.txt`. Zip it as
`Shockwave-TraceLab-windows-x64.zip`. Don't commit the zip.

Linux (Rocky/RHEL 8 and newer): `native/packaging/package-linux.sh` in the
`segybuild` Docker image (`native/Dockerfile`, rockylinux:8, Qt 5.15) builds,
runs segytest and packs `Shockwave-TraceLab-linux-x64.zip`: `TraceLab`
launcher script + `TraceLab.bin` + Qt5/ICU libs in `lib/` + Qt plugins.
Verified on a clean rockylinux:9 container (all libraries found, a file
loads offscreen). Keep the code Qt5-compatible: use `eventPos(e)` /
`eventGlobalPos(e)` for mouse events, no Qt 6-only calls.

## Performance status (6 GB file, 603k traces, 16 threads)

| Operation | Time |
|---|---|
| Load + pyramid | 4.2–5.7 s (~1 GB/s, I/O bound) |
| Repaint, full view | 25–80 ms (first paint after load up to ~140 ms) |
| Wiggle, full view | 13-41 ms per paint (span fill; was ~135 ms) |
| x-f display | 0.36 s (at most 4096 traces, stride shown) |
| Flatten (whole file, streamed) | 7.9 s |
| Auto-pick seabed | 0.9 s |
| Trace Header Ranges | 3.0 s (cold headers) |
| f-k display, full view | 1.5 s (header scan in parallel; was 4.5 s) |
| Signal/Noise (SIGCOR port) | 0.7 s |
| Phase Estimate, full view | 0.05 s (~4M samples, every Nth trace) |
| Spectrum / Histogram / Autocorrelation | < 0.1 s (visible data) |
| Octave Bands | 0.09 s + 0.18 s drawing on the UI thread |
| Envelope / attributes (whole file, write + reload) | 12 s + 7 s reload (was 21 s) |
| Spectral Whitening / Deconvolution (whole file) | 15 s / 18 s (I/O bound: 6 GB in, 6 GB out) |
| f-k Filter (whole file) | 25 s (was 62 s: weight table, packed FFTs, 25 % overlap) |

Per-trace kernels (single thread, 2501 samples): `segybench processing`
— envelope 89 us, instantaneous frequency 181 us, whitening 125 us, decon
141 us, Ormsby 81 us, f-k 225 us per trace (14.5 ms per 128-trace panel,
2.6 ms effective on 16 threads: memory-bound).

Signal/Noise follows the user's MATLAB reference `sigcor_spectr_stndrd.m`
(see the README section); keep `testSigcorAgainstReference` passing when
changing it.

Not yet measured through the GUI on the 6 GB file: Bandpass (its dialog is
non-modal, the hook couldn't accept it), Calculator, Time-Depth.

## Open observations (to do / could be better)

**Next up (status 2026-11-26; everything else requested is done and pushed)**
- **Failing test:** `segytest` reports 1 failure in 88,412 checks:
  `test_main.cpp:1694`, Signal/Noise "both paths covered" (accepted 45,
  low-correlation 0). It comes from commit `7e8ada2` and fails on that
  commit alone too. Probable cause: `std::normal_distribution` gives
  different noise on MSVC. Fix: seed a fixed sequence the test controls. It passes on
  Linux/GCC (Rocky build: 0 failures), which confirms the MSVC cause.
- **Print in wiggle mode:** Print and Export always draws variable
  density, even when the panel shows wiggles (found in the 2026-12-03
  interface audit; see the README section "Interface audit").
- **Slow spots on the 6 GB file:** loading a whole-file result back in
  takes 5–9 s; drawing Octave Bands stalls the UI for about 0.18 s;
  Bandpass, Calculator and Time-Depth are not yet timed (see above).
- Recommended order: the small fixes first, then the Basemap (item 1
  under "Missing" below).

**Inconsistencies left in the UI**
- (Fixed 2026-11-25: one number format, `QLocale::c()`, set in `main`;
  Spectrum/Histogram use Visible Data or the box like every other
  analysis; band/autocorrelation trace axes are 1-based; "Colour"
  everywhere; labels without colons; `=` also raises the gain.)
- Custom-painted text uses several pixel sizes (10–12 px) next to the
  system font; a small type scale would tidy this.
- Parameter dialogs use OK/Apply/Cancel, result windows use Recompute;
  Display Parameters applies every change at once and always edits the
  active panel (December 2026 simplification pass).
- Theme switching needs a restart (icons and inline styles are built once).
- Toolbar buttons can be hidden or (optional ones) added, not reordered.

**Functional gaps in what exists**
- The Background is drawn left of the curtain; velocity as colour *under*
  wiggles (both at once) is still to come.
- Open with Analysis writes a copy for a selection or a changed mapping
  (I/O of the selected traces); little-endian files are not read yet.
- Horizons live in memory only (export CSV to keep them); picks made on a
  flattened display stay on the flattened copy; no undo while picking.
- Seabed auto-pick handles dead and muted traces, but steep seabed with a
  weak first break is untested on real data other than PARAGON.
- Time-depth conversion: velocities assumed m/s, input start time assumed
  0 (delay recording time ignored), no datum correction (as decided).
- x-f on a huge view shows every Nth trace (by design); hovering reports
  the real trace number.

**Not verified by test or screenshot**
- Theme-switch restart flow (`QProcess::startDetached`), Report a Bug
  actually opening a mail client, middle-drag pan, double-click on the
  seismic, f-k grouped drag-zoom, Send Zoom/Display, Lock View, Read
  Attribute, Trace Inspector "Follow cursor", Write Horizon to Header.

## Missing compared with other 2D tools (simplest and most useful first)

1. **Basemap**: a small map of the line(s) from CDP X/Y, with line
   intersections — orientation and line ties. (3D data has the Survey Map
   now, View > Survey Map, COPILOT 73; the 2D line map is still open and
   could reuse `viewer/survey_map` and its window.)
2. **SEG-Y import options**: done -- header mapping with templates, trace
   selection, rev 2 data start and extended text headers (File > Open with
   Analysis). Still open: little-endian data, SU files (COPILOT 64).
3. **Axes and output**: x-axis by shotpoint / CDP / distance, km scale bar,
   export to PNG/PDF at a fixed scale (traces/cm, cm/s).
4. ~~Draw the Background dataset~~ (done as the curtain) -- next:
   velocity colour behind wiggles.
5. ~~Attributes~~ (done, Processing > Attributes; one-sided data such as
   envelope and instantaneous frequency now spans its own min..max) — next:
   sweetness, RMS amplitude in a window.
6. **Simple processing**: top mute, spectral shaping (COPILOT item 12).
   Done: f-k filter, spectral whitening, predictive deconvolution — all
   with one whole-trace design window; time-variant windows, f-k polygons
   and gather-aware f-k panels are the obvious next steps.
7. **Interpretation**: fault sticks, undo while picking, a ruler for
   distance, dip and apparent velocity (COPILOT item 8).
8. **Sessions**: remember open datasets, horizons and views between runs.
9. **Header math**: set header values from a formula.
10. Batch / command-line conversion (lower priority).

Phase: Analysis > Phase Estimate (COPILOT item 41) — max kurtosis and
min entropy (varimax), plus their agreement; next could be time windows
(seabed vs. deep) and a time-variant rotation.

Also still open from `COPILOT.md`: 3 (processing ideas), 4 (cut/copy/paste
on the selection box — the Edit menu was removed until this exists), 5
(F-K line drawing), 8 (slope measurement), 12 (spectral shaping).
