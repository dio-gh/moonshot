<p align="center"><img src="docs/moonshot.png" width="128" height="128" alt="Moonshot icon"></p>

# Moonshot

Moonshot is a software media player for Windows. It decodes video and audio on
the CPU. Its parsers and decoders use [Wuffs](https://github.com/google/wuffs),
a memory-safe language that compiles to C. C and C++ code handles file access,
some container and codec logic, scheduling, rendering and Windows integration.
The default video renderer uses Direct3D 12 for presentation.

**This is an alpha.** Expect bugs, missing features and rough edges.

## Formats

- **Containers** include WebM and Matroska (`.webm`, `.mkv`, `.mka`), MP4 and QuickTime
  (`.mp4`, `.m4a`, `.mov`), Ogg Vorbis (`.ogg`, `.oga`), and raw FLAC, MP3, AAC
  (`.aac`) and LOAS/LATM streams.
- **Video** includes VP9, AV1 and H.264 (AVC). Supported BT.2020 PQ and
  HLG video can use 10-bit HDR output through Direct3D 12 when HDR is enabled
  on the display. HLG is converted to PQ. On SDR displays and with the GDI
  renderer, Moonshot tone-maps these pictures to SDR.
- **Audio** includes Opus, Vorbis, AAC (LC, HE-AAC with SBR and PS), MP3, FLAC,
  AC-3, E-AC-3, TrueHD/MLP, ALAC, PCM and ADPCM/G.711. Moonshot can send up
  to eight channels to a matching output device. It mixes supported layouts
  down to stereo when needed.
- **Subtitles** include SRT/UTF-8, SSA/ASS, WebVTT and PGS.

Support varies by container, profile and track configuration.

## Build

Build on Windows 10 or 11 (x64) with Windows PowerShell, Git,
[Go](https://go.dev/dl/) 1.25 or later, and [LLVM](https://releases.llvm.org/)
(clang, clang++, llvm-rc and llvm-readobj) with the Windows SDK, for example from the Visual
Studio Build Tools.

```
powershell -NoProfile -ExecutionPolicy Bypass -File build.ps1
```

The player is written to `build\Moonshot.exe`. The first build clones Wuffs
at a pinned commit into `third_party\wuffs` and builds its code generator.

Prebuilt alpha builds are on the
[releases page](https://github.com/dio-gh/moonshot/releases).

## Usage

Run `Moonshot.exe [FILE]`, press **O** to open a file, or drop a file onto the
window. Each file opens with its picture at 2/3 of the display, keeping its
aspect. When a file has Japanese audio and English subtitles, those play by
default, preferring an honorific English track (language code `enm`) when
there is one. Automatic selection skips signs/songs-only and forced tracks.

| Key | Action |
| --- | --- |
| Space | Pause or resume |
| `,` / `.` | Step one picture back or forward while paused. Hold to play |
| Left / Right | Previous or next keyframe |
| Home / End | First or last picture |
| 0 to 9 | Jump to 0% to 90% of the duration |
| G | Go to a position |
| L | Toggle looping |
| A | Cycle audio tracks in Matroska, WebM and MP4-family files |
| S | Cycle subtitle tracks |
| I | Toggle frame information |
| D | Open diagnostics |
| E | Export the current picture as PNG |
| R | Toggle fractional refresh-rate matching |
| Alt+Enter | Toggle full screen |
| O | Open a file |
| Esc or Q | Close |

Audio switching can pause playback briefly. Automatic subtitle selection
follows the audio track when language information is available. If you
select a subtitle track or turn subtitles off with **S**, that choice
takes priority. Moonshot can fall back to another audio track if a preferred
format fails its initial check. A damaged packet later in playback does
not trigger a track change.

In MKV and WebM files with usable Cues you can seek while indexing continues.
The first picture after an early seek can be provisional. Moonshot rechecks the
position when the index is ready and corrects the picture if necessary.

Choose a file on a local disk, network share or cloud-backed drive. Windows
may download the file while reading it. Moonshot also looks for matching
`.srt`, `.ass` and `.ssa` files beside the video. Web addresses are unsupported.
Subtitle text cannot request an image file or select a font by path. MP4
tracks that need media data from another file are unsupported.

Mouse: drop a file onto the window to open it. In full screen, the cursor
hides until the mouse moves.

Command-line options: `--threads 1..64`, `--ahead 2..12`, `--match-refresh`,
`--gdi` (compatibility renderer), `--uncapped` (benchmark video without pacing
or audio), `--diagnose`, `--trace FILE`. Run `Moonshot --help` from a console
for the full list.

### Ordered chapters

Use `Moonshot.exe --ordered-chapters FILE` to follow the default ordered
edition in a supported Matroska video. The player reads the chapter list
and builds an index before playback. Without this option it plays the file
in storage order.

This experimental mode handles chapters in one file. It refuses editions
that require another segment and never searches for a missing file. Audio
can take time to catch up after a backward cut or a jump into a long track.
Ordered playback keeps the source speed. Use the normal mode for fractional
refresh matching, audio-only files and the `--count` and `--probe` commands.

## Alpha limitations

The renderer leaves the Windows HDR setting unchanged. HDR buffer tests
cover conversion and readback. Physical HDR displays and moves between
different display types still need testing. High-resolution HLG conversion
can fall behind playback. Changing or losing an output device can briefly
interrupt playback.

With fractional refresh matching enabled, the first picture can stay on
screen for an extra refresh. This was observed when matching 59.94 fps
video to a 60 Hz display.

Some files need a longer seek history to reproduce the exact audio samples
heard during uninterrupted playback. This includes distant AAC seeks with
perceptual noise substitution. Some subtitle layouts differ from other
players. Windows still handles font shaping and glyph rendering.

## License and provenance

Moonshot runs without external media libraries or system codecs. Its own
Wuffs, C and C++ sources build into one executable that uses Windows system
libraries. Some of these sources adapt code and data from other projects.

Moonshot's original code is under the MIT license (see LICENSE). The
decoders implement parts of the VP9 and AV1 bitstream specifications,
ITU-T H.264, ISO/IEC 14496-3 (AAC), ATSC A/52 (AC-3 and E-AC-3), ISO/IEC
11172-3 (MP3), RFC 6716 (Opus), RFC 9639 (FLAC), the Vorbis I specification,
RFC 9559 (Matroska) and ISO/IEC 14496-12 (MP4). Tests compare decoded pictures
and PCM samples with reference outputs, including FFmpeg's.

The following components retain their upstream notices.

- `opus/`: adapted from libopus 1.6.1, the maintained RFC 6716 reference
  decoder (BSD license, `opus/LICENSE-libopus`).
- `vp9/` and `av1/`: some tables and transform code adapted from libvpx
  and libaom (BSD licenses, `vp9/LICENSE-libvpx` and `av1/LICENSE-libaom`).
- `truehd/`, `mp3/decoder.wuffs`, `mp3/layer3.wuffs`, `subtitle/pgs.wuffs`
  and `ebml/lzo1x.wuffs`: follow FFmpeg's decoders, so they are under the
  GNU LGPL 2.1 or later. Their complete source is here, so
  you can change them and rebuild Moonshot.exe with `build.ps1`.

The project is replacing adapted parts with independent implementations.
Each notice stays in place while the corresponding code remains.

The Wuffs base library compiled into the player keeps its MIT/Apache-2.0
license. See THIRD_PARTY_NOTICES.txt for the full license texts.
