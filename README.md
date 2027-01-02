<p align="center"><img src="docs/moonshot.png" width="128" height="128" alt="Moonshot icon"></p>

# Moonshot

Moonshot is a software media player for Windows. It decodes video and audio on
the CPU. Its parsers and decoders use [Wuffs](https://github.com/google/wuffs),
a memory-safe language that compiles to C. C and C++ code handles file access,
some container and codec logic, scheduling, rendering and Windows integration.
The default video renderer uses Direct3D 12 for presentation.

**This is an alpha.** Expect bugs, missing features and rough edges.
A first seek on a large file can be slow while the player verifies container
boundaries, reconstructs predicted pictures or builds audio history. Later
seeks reuse work from this open file. Very high resolution playback may miss
frames. Resizing or switching display modes during playback
can briefly disturb frame cadence or stretch the previous picture.

## Formats

- **Containers** include WebM and Matroska (`.webm`, `.mkv`, `.mka`), MP4,
  QuickTime, 3GP, AVI, IVF, MPEG program and transport streams, ASF (including
  WMV and WMA), FLV, RealMedia and Bink 1 (BIKi).
- **Audio files** include Ogg Vorbis, WAV, AU, FLAC, Monkey's Audio (APE),
  MP2, MP3, AAC (ADTS and LOAS/LATM), AMR-NB, AMR-WB, AC-3 and E-AC-3.
- **Video** includes VP6F, VP8, VP9, AV1, H.264 (AVC), H.265 (HEVC), MPEG-4
  Part 2, H.263, Motion JPEG, MPEG-1 and MPEG-2 video, Ut Video, WMV7,
  WMV8, selected VC-1 / WMV9 streams, RealVideo 2.0 and Bink 1. Moonshot
  decodes HEVC in Matroska, MP4 and MOV on the CPU. Supported BT.2020 PQ and
  HLG video can use 10-bit HDR output through Direct3D 12 when HDR is enabled
  on the display. HLG is converted to PQ. On SDR displays and with the GDI
  renderer, Moonshot tone-maps these pictures to SDR.
- **Audio** includes Opus, Vorbis, AAC (LC, HE-AAC with SBR and PS), MP3, FLAC,
  AC-3, E-AC-3, TrueHD/MLP, ALAC, PCM, ADPCM/G.711, MP2, AMR-NB, AMR-WB,
  selected WMA Standard and WMA Pro streams, Bink DCT audio and mono Cook
  audio. Moonshot can send up
  to eight channels to a matching output device. It mixes supported layouts
  down to stereo when needed.
- **Subtitles** include SRT/UTF-8, SSA/ASS, WebVTT and PGS.

IVF playback supports VP8, VP9, AV1, AV2 and selected other video formats,
including H.264 and HEVC with in-band Annex B parameter sets. Moonshot can
also read tightly packed 8-bit I420 and YV12 pictures in IVF. The reader
uses the timestamps in the file. It cannot infer arbitrary missing timing
or join split pictures across records.

AV2 playback is experimental. Moonshot can read selected elementary
streams and AV2 video in Matroska, MP4 and IVF. It displays one view at
a time, including on supported layered streams. Complex streams may exceed
the available CPU time even with multiple cores. Support varies by container,
profile and track configuration. For timing and other restrictions, see
[Alpha limitations](#alpha-limitations).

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

The bottom strip contains playback, chapter navigation and volume controls.
Click the scrubber or drag and release to seek. Hover anywhere in a chapter
to see its name alongside the time at the pointer. The player reads supported
Matroska and MP4 chapter markers. Hover to see a nearby picture while
Moonshot prepares a closer preview. The **Previews** percentage counts
positions with a picture at the current timeline width. It can change
when you resize the window. If playback runs low on buffered pictures,
Moonshot can pause preview work and resume it when playback catches up.
The counter may stop short of 100% on demanding files or when memory is limited.
A nearby picture can cover several positions without counting them all.
On demanding AV1 seeks, a still labeled **Keyframe** may appear first.
It shows an earlier picture until the requested frame is ready. Some
files show only a time and chapter name.

In fullscreen, move into the bottom strip to reveal the controls. Click the
video once to pause or resume, or twice to toggle fullscreen. The first
release toggles playback immediately. A double-click restores the prior
playback state. On paused video, the picture and sound can advance briefly
between clicks. Use **Alt+Enter** to switch modes without changing playback.

The usual minimum client size is 320 × 216 logical pixels for video and
320 × 136 for audio. Small work areas take priority. If space is tight,
the strip omits secondary controls and reduces the preview size.

Hover over a button for its shortcut and chapter destination. The status
line shows the selected tracks, names when available, track counts and
remaining and elapsed time. The mouse wheel adjusts the volume. Volume
controls are disabled when no audio is available.

Hover over the timeline or drag the scrubber to see the audio waveform.
The picture preview appears above the graph. On supported recordings,
Moonshot first samples short sections across the track to sketch the
waveform. As it analyzes the full track in the background, measured audio
levels replace the estimates. Use `--no-waveform` to skip that extra work.

Run `Moonshot.exe [FILE]`, press **O** to open a file, or drop a file onto the
window. Each picture fits within two thirds of the display, keeping its
aspect. When an untouched empty window grows to show its first video, it
keeps its upper-left corner if there is room.

When a file has Japanese audio and English subtitles, those play by
default, preferring an honorific English track (language code `enm`) when
there is one. Within a language, a full English track takes priority over
forced or signs-and-songs tracks. When there is no preferred English track,
Moonshot uses the file's default flags, then the first available subtitle.

| Key | Action |
| --- | --- |
| Space | Pause or resume |
| Page Up / Page Down | Previous or next chapter |
| M | Mute or unmute |
| Up / Down | Raise or lower volume by five percentage points |
| `,` / `.` | Step one picture back or forward while paused. Hold to play |
| Left / Right | Seek backward or forward five seconds |
| Ctrl+, / Ctrl+. | Previous or next keyframe |
| Home / End | Beginning or end of the current file |
| 0 to 9 | Jump to 0% to 90% of the duration |
| G | Go to a position |
| L | Toggle looping |
| V / Shift+V | Next or previous video track |
| B / Shift+B | Next or previous coded view in supported AV2 video |
| A | Cycle audio tracks when alternatives are available |
| S | Cycle subtitle tracks |
| I | Toggle frame information and dropped frame counts |
| D | Open diagnostics |
| E | Export the current picture as PNG |
| R | Toggle fractional refresh-rate matching |
| Alt+Enter | Toggle full screen |
| O | Open a file |
| Esc or Q | Close |

When opening AV2 video, Moonshot may show the first picture while it
prepares the next few. If the track has several views, press **B** or
**Shift+B** to switch between them. The status line shows the selected
view. With just one video track, **V** and **Shift+V** also switch views.
An ordered edition fixes the video selection. Switching tracks can pause
playback briefly.

Press **I** to see how many frames Moonshot detected as dropped in this
session and in the last two seconds of playback. Pausing freezes that
interval. Windows can provide incomplete display statistics, so the count
can be lower than the number of frames you missed.

Moonshot remembers your volume, mute and loop settings. It starts at
100% volume, unmuted and looping on the first launch. Changing the
volume also unmutes the player. Use `--no-settings` to ignore the saved
choices for one launch and leave them unchanged. Each window saves only
the settings you change.

Audio switching can pause playback briefly. Automatic subtitle selection
follows the audio track when language information is available. If you
select a subtitle track or turn subtitles off with **S**, that choice
takes priority. Moonshot can fall back to another audio track if a preferred
format fails its initial check. A damaged packet later in playback does
not trigger a track change.

You can seek by time in supported MKV and WebM files while indexing
continues. Moonshot can use a Cue to find a nearby keyframe. It checks
the destination and uses the completed index to correct the position
if needed. In a malformed file, a Cue can point to video that should
have been skipped. Use `--strict-seek` to verify the container
structure before jumping or generating previews. This can take longer.

For supported AAC tracks in MKV files, the player can restart audio
near the target while indexing continues. Earlier trimming or generated
noise can affect which samples you hear and when they play. Use
`--exact-aac-seek` to reconstruct the audio history. For both checks,
use `--strict-seek --exact-aac-seek` together. The explicit
`--local-aac-seek` option selects the default audio behavior.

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

### Reporting a playback problem

To collect a diagnostic log, choose a new file in a writable folder.
For example, from PowerShell in the folder containing Moonshot, run

```powershell
.\Moonshot.exe --flight-log "$HOME\Moonshot-test.msl"
```

Open the video, repeat the action that caused the problem and close the
player. If it hangs, completed blocks of the log are still useful.
Include the approximate time of the problem and what you did.

Recording is off by default. It writes a compressed file of up to
256 MiB. Recording a large index can slow down opening a file. If the
writer falls behind, the player can skip log entries to keep playing.

The log contains timings, playback actions, window dimensions,
and technical details such as packet sizes and timestamps. It omits
filenames, subtitle text and audio and video content. Media structure
can still identify a file.
Share the log only with someone you trust. Moonshot never uploads it.

The thread setting is a limit. How much work the player can share across
cores depends on the codec and how the file was encoded. Motion JPEG can
decode several pictures at once. Some MPEG-4 Part 2 recordings can decode
two predicted pictures alongside their next reference picture during
forward playback. For some high-resolution MPEG-4 Part 2 videos in MP4
files, Moonshot can work farther ahead when at least eight threads and
enough memory are available. Large VP8 pictures with multiple token partitions can
use up to four workers. Single-partition VP8 and low-priority previews
use one worker. Seeking and reverse playback can take a different path.

### Ordered chapters

Moonshot automatically looks for a default ordered edition in supported
Matroska video. It checks early metadata and the chapter index. Finding an
edition can delay playback while the player builds the timeline.

For a linked edition, the player checks segment IDs in other .mkv and
.webm files in the same folder on a local fixed drive. It ignores paths
stored in the video. It does not recurse into subfolders, follow links,
search network shares or fetch cloud placeholders for this lookup. It
checks at most 4,096 directory entries and 64 candidates, with at most
eight files in one timeline. Linked sources together can contain at most
8 GiB and 2,097,152 pictures in addition to the file you opened. Only that
file gets sidecar lookup. Linked subtitles become available after a complete
scan. They can appear late or be unavailable if their index exceeds its
memory budget.

If a required segment is missing, ambiguous or unsupported, automatic
playback can fall back to the original file in storage order. Use
`--ordered-chapters` for a full chapter scan and strict handling of
unavailable links, or `--no-ordered-chapters` to skip discovery and play
only the opened file. Ordered playback uses source speed. Use the
original timeline for fractional refresh matching. The `--count` and
`--probe` commands operate on the original file.

## Alpha limitations

The new readers handle selected combinations of tracks. A file can play
without sound if the audio format is unsupported. WMA Voice is unsupported.
WMA Standard support varies by configuration. WMA Pro currently targets
selected 44.1 kHz mono and stereo streams in ASF. RealMedia
support targets RealVideo 2.0 and mono Cook. The Bink decoder targets
BIKi with DCT audio and displays the colour image without alpha.

The VC-1 decoder targets progressive video. VP6F support targets
progressive Flash video without alpha. H.263 extensions, MPEG-4 Part 2
global motion compensation and older camera formats have partial coverage.
Static sprites and scalability are unsupported. Monkey's Audio support
covers versions 3.98 and 3.99 with mono or stereo audio.

Some audio, video and colour conversion paths can saturate a single CPU
core. Seeking in long recordings can
require an index of the whole file. MPEG program streams containing AVC
need an explicit stream map, in-band random access and timestamps.

AV2 playback needs a usable timeline and a starting point for the selected
view. In raw AV2 and IVF files, a view can begin later than other views.
Moonshot can start at an open-loop key frame and skip leading pictures
that need earlier data. Playback still requires the sequence header and
any long-term references the remaining pictures use. MP4 sync samples
require a closed key frame. MP4 edits that require hidden preroll are
unsupported.

Some bundled IVF records lack individual picture timestamps. Moonshot
can infer a regular cadence in limited cases and labels it in the track
description.

AV2 view selection displays a single coded picture at a time. Moonshot
does not composite auxiliary alpha or depth layers or assemble an atlas.
Conflicting colour metadata and some colour primaries, transfer functions
and matrices are unsupported. Identity colour requires full-range 4:4:4.
The player limits AV2 input to 16 MiB per temporal unit and allows up to
3 GiB per decode job for reference storage and working buffers. A file
may exceed these limits even when its picture dimensions fit.
AV2 tiles can exceed 4096 pixels in width when the stream's level and
tier allow it. In raw AV2 streams, Moonshot may miss timing information
in metadata units larger than 64 KiB.

The HEVC decoder targets Main and Main 10, with support for some 4:4:4
streams. It decodes the base layer. Enhancement layers, screen content
coding and separate colour planes are unsupported. High-bitrate material
can exceed the available CPU throughput.
If an HEVC recording has missing data, press **D** to check the current
picture. Moonshot can resume when it reaches a usable restart point.
It cannot reconstruct missing sections of a damaged file.
Opening large files, seeking across long intervals between keyframes and
starting reverse playback without cached pictures can take time. Switching
fullscreen with Alt+Enter can skip a picture during the transition. A quick
resize can briefly show a cropped or softer picture.

The renderer leaves the Windows HDR setting unchanged. Physical HDR displays,
moves between unlike displays and discrete speaker routing need hardware
verification. High-detail HLG video can be expensive to convert to SDR.
Changing or losing an output device can briefly interrupt playback.
The first picture can appear as a still preview during device startup.
Refresh matching targets the display cadence once the playback clock runs.
On supported SDR displays the player uses DirectComposition to keep
the picture fitted during window changes. The previous picture can
briefly be rescaled while the next one is drawn. Switching display
modes can leave part of the old control strip visible for a refresh.
When other windows cover the player, Windows can discard pictures.
A decoder frame count alone cannot show whether every picture reached
the display.

Even when the player is visible, an occasional frame can be dropped.
Resizing or switching to fullscreen can cause a brief flash. During
rapid seeks, a picture already sent to the display can still appear
after the next click. Some videos require hundreds of earlier pictures
to reconstruct a seek target, so these jumps can take longer.

On some videos, Moonshot can keep a short sequence of recently displayed
pictures in memory to replay the same section faster. A first jump can
still take time, especially with a long AC-3 or E-AC-3 audio track.

A distant seek in an HE-AAC track can take time because the player may
have to replay earlier packets. 960-sample HE-AAC is unsupported.
Subtitles that started before a jump can appear late. Some subtitle
layouts differ from other players. Windows handles font shaping and
glyph rendering.

## License and provenance

Audio and video playback requires no external media libraries or Windows
media codecs. The Wuffs, C and C++ sources build into one executable that
uses Windows system libraries. Some of these sources adapt code and data
from other projects.

Moonshot's original code is under the MIT license (see LICENSE). The
decoders implement parts of RFC 6386 (VP8), the VP9, AV1 and AV2 bitstream
specifications, ITU-T H.263, H.264 and H.265, ISO/IEC 14496-2 (MPEG-4
Visual), SMPTE ST 421 (VC-1), ISO/IEC 14496-3 (AAC), ATSC A/52 (AC-3
and E-AC-3), ISO/IEC 11172-3 (MP2 and MP3), 3GPP TS 26.073 (AMR-NB) and TS 26.173 (AMR-WB),
RFC 6716 (Opus), RFC 9639 (FLAC), the Vorbis I specification,
RFC 9559 (Matroska) and ISO/IEC 14496-12 (MP4). Tests compare decoded pictures
and PCM samples with reference outputs, including FFmpeg's. For formats
with incomplete public descriptions, synthetic test streams and independent
decoders also helped establish how encoded values map to pictures and sound.

The following components retain their upstream notices.

- `vp8/` extends the Wuffs VP8 intra decoder to handle video. Motion JPEG
  uses the Wuffs JPEG decoder with extra handling for video frames.
- `opus/`: adapted from libopus 1.6.1, the maintained RFC 6716 reference
  decoder (BSD license, `opus/LICENSE-libopus`).
- `vp9/` and `av1/`: some tables and transform code adapted from libvpx
  and libaom (BSD licenses, `vp9/LICENSE-libvpx` and `av1/LICENSE-libaom`).
- `truehd/`, `mp3/decoder.wuffs`, `mp3/layer3.wuffs`, `subtitle/pgs.wuffs`
  and `ebml/lzo1x.wuffs` retain FFmpeg attribution and are under the
  GNU LGPL 2.1 or later. Their complete source is here, so
  you can change them and rebuild Moonshot.exe with `build.ps1`.

The project is replacing adapted parts with independent implementations.
Each notice stays in place while the corresponding code remains.

The Wuffs base library compiled into the player keeps its MIT/Apache-2.0
license. See THIRD_PARTY_NOTICES.txt for the full license texts.
