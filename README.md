<p align="center"><img src="docs/moonshot.png" width="128" height="128" alt="Moonshot icon"></p>

# Moonshot

Moonshot is a software-only media player for Windows. Its demuxers and decoders
are written in [Wuffs](https://github.com/google/wuffs), a memory-safe language
that compiles to C. Decoding runs entirely on the CPU, with no GPU decode or
system codecs.

**This is an alpha.** Expect bugs, missing features and rough edges.

## Formats

- Containers: WebM and Matroska (`.webm`, `.mkv`, `.mka`), MP4 and QuickTime
  (`.mp4`, `.m4a`, `.mov`), Ogg (`.ogg`, `.oga`), and raw FLAC, MP3, AAC
  (`.aac`) and LOAS/LATM streams.
- Video: VP9, AV1 and H.264 (AVC). HDR video (PQ and HLG) is tone-mapped to
  SDR.
- Audio: Opus, Vorbis, AAC (LC, HE-AAC with SBR and PS), MP3, FLAC, AC-3,
  E-AC-3, TrueHD/MLP, ALAC, PCM and ADPCM/G.711. Multichannel audio is
  downmixed to stereo.
- Subtitles: text (SRT/UTF-8), SSA/ASS, WebVTT and PGS.

## Build

Requirements: Windows 10 or 11 (x64), Windows PowerShell, Git,
[Go](https://go.dev/dl/) 1.25 or later, and [LLVM](https://releases.llvm.org/)
(clang, clang++ and llvm-rc) with the Windows SDK, for example from the Visual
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
there is one; signs/songs-only and forced subtitle tracks are passed over.

| Key | Action |
| --- | --- |
| Space | Pause or resume |
| `,` / `.` | Step one picture back or forward while paused; hold to play |
| Left / Right | Previous or next keyframe |
| Home / End | First or last picture |
| 0 to 9 | Jump to 0% to 90% of the duration |
| G | Go to a position |
| L | Toggle looping |
| S | Cycle subtitle tracks |
| I | Toggle frame information |
| D | Open diagnostics |
| E | Export the current picture as PNG |
| R | Toggle fractional refresh-rate matching |
| Alt+Enter | Toggle full screen |
| O | Open a file |
| Esc or Q | Close |

In MKV and WebM files with Cues, seeking, the keyframe keys and stepping back
work right away, before indexing finishes.

Mouse: drop a file onto the window to open it. In full screen, the cursor
hides until the mouse moves.

Command-line options: `--threads 1..64`, `--ahead 2..12`, `--match-refresh`,
`--gdi` (compatibility renderer), `--uncapped` (benchmark video without pacing
or audio), `--diagnose`, `--trace FILE`. Run `Moonshot --help` from a console
for the full list.

## License and provenance

Moonshot does not include, bundle or link against libvpx, libaom, libopus,
FFmpeg or any other media library: none of their source files or binaries
are in this repository or in Moonshot.exe. The player links only to
Windows system libraries and to C code generated from Moonshot's own Wuffs
sources.

Moonshot is under the MIT license (see `LICENSE`). Its demuxers and
decoders implement the published specifications: the VP9 and AV1
bitstream specifications, ITU-T H.264, ISO/IEC 14496-3 (AAC), ATSC A/52
(AC-3 and E-AC-3), ISO/IEC 11172-3 (MP3), RFC 6716 (Opus), RFC 9639
(FLAC), the Vorbis I specification, RFC 9559 (Matroska) and ISO/IEC
14496-12 (MP4). Established decoders, FFmpeg among them, served as test
oracles: Moonshot's output was compared with theirs sample by sample.

Some of Moonshot's Wuffs sources were written by adapting parts of other
projects' source code. Those files keep the projects' notices:

- `opus/`: adapted from libopus 1.6.1, the maintained RFC 6716 reference
  decoder (BSD license, `opus/LICENSE-libopus`).
- `vp9/` and `av1/`: some tables and transform code adapted from libvpx
  and libaom (BSD licenses, `vp9/LICENSE-libvpx` and `av1/LICENSE-libaom`).
- `truehd/`, `mp3/decoder.wuffs`, `mp3/layer3.wuffs`, `subtitle/pgs.wuffs`
  and `ebml/lzo1x.wuffs`: follow FFmpeg's decoders, so they are under the
  GNU LGPL 2.1 or later rather than MIT. Their complete source is here, so
  you can change them and rebuild Moonshot.exe with `build.ps1`.

These adapted parts will be replaced in upcoming releases: rewritten from
the specifications wherever the specifications allow, and reworked
independently where they don't (MLP/TrueHD, PGS and LZO1X have no public
specification). Each notice above will be removed once the files it covers
have been replaced.

The Wuffs base library compiled into the player keeps its MIT/Apache-2.0
license. Full license texts: `THIRD_PARTY_NOTICES.txt`.
