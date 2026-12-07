# stitch — translation-only image stitcher (an ICE replacement for screenshot pans)

Files: `stitch.c` (the whole stitcher, command line), `stitch_gui.cpp` (optional Qt front end),
`CMakeLists.txt` (builds both), `github-actions-windows.yml` (builds the Windows .exe files online).

One C99 file, no libraries beyond the C standard library and libm.
Written to stitch video screenshots (anime backgrounds etc.) where the camera
only pans/tilts sideways or up/down. It does that one job; it is not a general
panorama tool.

## Build and run

    cc -O2 -std=c99 -o stitch stitch.c -lm
    ./stitch --selftest                      # run after ANY change; must print PASS
    ./stitch -o out.png shot1.jpg shot2.jpg shot3.jpg ...

Options: `-o FILE` (PNG), `-v` (show every pair compared), `--machine` (status lines for GUIs), `--min-ncc X`
(default 0.80; lower it if big parts of the frames are animated, raise it to
be stricter). Input: baseline JPEG, PNG (8/16-bit, non-interlaced), PPM (P6).
File order does not matter. Frames that cannot be matched to the main group
are reported as SKIPPED and left out (e.g. an unrelated close-up).

## Qt GUI (stitch_gui.cpp)

Debian/Ubuntu:

    sudo apt install build-essential cmake qt6-base-dev     # or: qtbase5-dev
    cmake -S . -B build && cmake --build build
    ./build/stitch-gui                                      # optionally: ./build/stitch-gui shot*.jpg

(No CMake? `g++ -std=c++17 -fPIC stitch_gui.cpp -o stitch-gui $(pkg-config --cflags --libs Qt6Widgets)`
and `cc -O2 -o stitch stitch.c -lm`, with both programs in the same folder.)

Add screenshots with the button or by dragging them onto the window. Press Stitch.
Each image in the list is annotated: placed at (x, y), or SKIPPED in red when it
does not overlap the others. The result is shown in a zoomable preview
(Ctrl+wheel zooms, drag pans); "Save as..." writes PNG or JPEG. The match
threshold box is the `--min-ncc` option. The log pane shows the tool's own output.

**Status of the GUI: written but NOT compiled or run by its author** (the environment
it was written in had no Qt development files). It is deliberately small and uses only
APIs common to Qt 5.15 and Qt 6, but expect that a compile error or two may need fixing
on first build. The command-line tool and the machine interface below ARE tested.

**Design:** the GUI does no image processing. It runs `stitch --machine ...` as a
subprocess and reads these tab-separated lines from stdout (human-readable log goes
to stderr):

    PROGRESS <done> <total>          after every image pair compared
    PLACED   <path> <x> <y>          image used, top-left in the output
    SKIPPED  <path> <ncc> <partner>  image left out, best correlation seen
    FAILED   <path>                  file could not be read
    OUTPUT   <path> <width> <height> result written

Paths are echoed exactly as passed on the command line. Keeping this interface
stable means the GUI can be rewritten in any toolkit without touching the stitcher.
Known GUI limit: the preview loads the whole result into memory.

## Windows 11

What you get: `stitch.exe` (one self-contained file: no installer, no DLLs) and
`stitch-gui.exe` (the Qt window; Windows requires Qt's DLLs next to it, which
`windeployqt` collects, so it ships as a folder/zip). Keep `stitch.exe` in the same
folder as `stitch-gui.exe`. Double-click `stitch-gui.exe`, or drag screenshots onto it.
Windows SmartScreen may warn about an unsigned program: "More info" -> "Run anyway".

**Status: not yet built or run on Windows by its author** (no Windows tools were available).
What was done instead: file names are handled as UTF-8 with the converters checked by
`--selftest`; the Windows-only code path was type-checked against stand-in declarations;
and the Linux build is unchanged and tested. Expect a possible compile error on the first
Windows build - the CI step below runs `stitch.exe --selftest` so a Windows build checks itself.

**Easiest way to get the .exe files (no compiler on your PC):** use GitHub's free build servers.
1. Create a repository; upload `stitch.c`, `stitch_gui.cpp`, `CMakeLists.txt`, `README.md`.
2. Add `github-actions-windows.yml` as `.github/workflows/windows.yml`.
3. Repository -> Actions -> "Windows build" -> Run workflow. Download `stitch-windows-x64`.

**Building locally:** install Visual Studio Build Tools (C++), CMake and Qt 6 (MSVC 2022 64-bit kit), then in
an "x64 Native Tools Command Prompt":

    cmake -S . -B build -A x64 -DCMAKE_PREFIX_PATH=C:\Qt\6.8.0\msvc2022_64
    cmake --build build --config Release
    build\Release\stitch.exe --selftest
    mkdir dist & copy build\Release\*.exe dist
    C:\Qt\6.8.0\msvc2022_64\bin\windeployqt --release --no-translations --compiler-runtime dist\stitch-gui.exe

(MinGW also works: `gcc -O2 -static -o stitch.exe stitch.c -lshell32`.)
Only the command-line tool needed? That last line alone gives a standalone `stitch.exe`.

Windows notes: `cmd` does not expand `*.jpg`; in PowerShell use
`stitch -o out.png (Get-ChildItem shot*.jpg).Name`. Non-ASCII file names are supported.

## How it works (stages, in source order)

1. **Image I/O** (`jpeg_decode`, `inflate_buf`/`png_decode`, `write_png`):
   own JPEG baseline decoder, own inflate, own deflate (LZ77 + fixed Huffman).
   Verified against libjpeg/zlib/PIL: JPEG within 0.02 grey levels on average.
2. **Pyramid** (`frame_pyramid`): luma planes, box-filtered by 2 until <= 256 px.
3. **Pairwise alignment** (`coarse_peaks`, `align_pair`): at the coarsest level
   the normalised cross-correlation (NCC) of EVERY shift is computed with one
   FFT correlation + integral images (each shift normalised by its own
   overlap). The top peaks are kept as hypotheses (repeating textures such as
   roof tiles create false peaks), each is refined level by level (+-2 px per
   level) to full resolution, and the best full-resolution NCC wins.
   Real overlaps score ~0.91-0.998; unrelated images <= ~0.6.
4. **Placement** (`place_frames`): edges with NCC >= `--min-ncc` form a graph;
   the largest connected group is kept; positions come from a spanning tree
   and are then refined by weighted least squares over ALL edges so sub-pixel
   disagreement does not accumulate along a chain. Positions are rounded to
   whole pixels (no resampling, so the output stays crisp).
5. **Compositing** (`composite`, `fl_maxflow`): frames are painted in
   breadth-first order. In each overlap a minimum-cost s-t graph cut (Dinic
   max-flow, on 4x4-pixel blocks) chooses the seam. Cost = colour difference,
   so the seam runs where frames agree and routes AROUND moving characters
   instead of slicing them.

## Known limits (deliberate, or not yet done)

- Pure translation only: zooms, rotations, perspective will not match (those
  frames are SKIPPED, not mangled).
- Integer-pixel placement: up to ~0.5 px misregistration; hidden by the seam
  search in practice. A sub-pixel option would resample one frame (softer).
- Parallax layers (background scrolling at a different speed than the
  foreground) cannot be aligned by one shift; the seam picks one layer.
- Progressive/arithmetic JPEG is rejected with a message (re-save as PNG).
- All image pairs are compared: fine up to a few dozen frames, O(n^2) beyond.
- Output is a bounding rectangle; uncovered corners are black.

## Tunables in the source
`SEAM_BS` (seam block size), `SEAM_EPS` (seam length penalty), the 0.85 /
`min_ncc - 0.2` hypothesis thresholds in `align_pair`, `CHAIN` in `deflate_fixed`.

Tested with GCC 13 on x86-64 Linux: clean under -Wall -Wextra -pedantic, clean
under AddressSanitizer + UBSan. Not yet tested on other compilers/platforms.
