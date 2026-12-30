// Subtitle tracks for the Moonshot viewer: the parsed, render-ready model.
//
// The Wuffs subtitle package parses ASS/SSA and SRT structure (script.wuffs),
// override blocks, SRT/WebVTT markup and timestamps (text.wuffs), and
// PGS segments (pgs.wuffs). subtitle_track.c is the glue that
// turns those tokens into the structures below. A renderer only reads them.
#ifndef MOONSHOT_SUBTITLE_TRACK_H
#define MOONSHOT_SUBTITLE_TRACK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

enum sub_codec {
  SUB_CODEC_NONE,
  SUB_CODEC_SRT,     // S_TEXT/UTF8 and .srt sidecars
  SUB_CODEC_ASS,     // S_TEXT/ASS, S_ASS, S_TEXT/SSA, S_SSA and .ass/.ssa sidecars
  SUB_CODEC_WEBVTT,  // S_TEXT/WEBVTT
  SUB_CODEC_PGS,     // S_HDMV/PGS
};

// Colours are ASS-style 0xAABBGGRR: alpha 0 is opaque and 0xFF transparent.
enum { SUB_COLOR_PRIMARY, SUB_COLOR_SECONDARY, SUB_COLOR_OUTLINE, SUB_COLOR_BACK };

struct sub_style {
  char name[64];
  wchar_t font[64];
  float size;           // script pixels (PlayResY units), cell height as in VSFilter
  uint32_t colors[4];
  bool bold, italic, underline, strike;
  bool bidi_auto;  // ASS Encoding -1: resolve direction across style runs
  float scale_x, scale_y;  // percent
  float spacing;           // script pixels
  float angle;             // degrees: the default \frz
  int border_style;        // 1 outline + shadow, 3 opaque box
  float outline, shadow;   // script pixels
  int alignment;           // numpad 1..9
  int margin_l, margin_r, margin_v;
};

// A span of text with uniform style. text is UTF-16 without terminator.
// A run never contains line breaks: breaks are separate runs with
// SUB_RUN_HARD_BREAK. Soft breaks (\n) are resolved at parse time by the
// event's wrap style: a hard break for WrapStyle 2, otherwise a space.
enum { SUB_RUN_TEXT, SUB_RUN_HARD_BREAK, SUB_RUN_DRAWING };

// One command of an ASS vector drawing (\p, vector \clip), in drawing
// units: script pixels times 2^(1 - scale) for \p<scale>. SUB_PATH_CUBIC
// comes in threes (two control points, end point). B-splines (s, p) are
// converted to cubics at parse time.
enum { SUB_PATH_MOVE, SUB_PATH_LINE, SUB_PATH_CUBIC, SUB_PATH_CLOSE };

struct sub_path_op {
  int op;
  float x, y;
}; 

struct sub_run {
  int kind;
  const wchar_t* text;
  uint32_t length;
  wchar_t font[64];
  float size;
  uint32_t colors[4];
  bool bold, italic, underline, strike;
  float outline_x, outline_y, shadow_x, shadow_y;  // script pixels
  float scale_x, scale_y, spacing;
  int border_style;
  // Transforms (libass semantics): rotations in degrees about the event's
  // origin (\org, else the anchor), shear factors \fax \fay.
  float frx, fry, frz, fax, fay;
  float be;    // \be passes (3x3 box blur), script units as given
  float blur;  // \blur Gaussian radius, script pixels
  // \kf sweep in progress: the left karaoke_fill fraction of the run is
  // filled with colors[PRIMARY], the rest with colors[SECONDARY]. -1: none
  // (\k and \ko are resolved to plain colours for the time of the event).
  float karaoke_fill;
  // Karaoke syllable (1-based count of \k tags in the event; 0: none). A
  // syllable may span several runs (style changes, \N, wrapping): \kf
  // sweeps one x across all of them, as libass.
  uint32_t karaoke_syllable;
  // SUB_RUN_DRAWING: event->paths[path_first .. +path_count], drawing units
  // scaled by drawing_scale (1 / 2^(p - 1)); \pbo baseline offset.
  uint32_t path_first, path_count;
  float drawing_scale, pbo;
};

// A PGS rectangle: premultiplied BGRA, w * h pixels, in the PGS video
// coordinate space (video_w x video_h of the event).
struct sub_bitmap {
  int x, y, w, h;
  uint32_t* bgra;
};

enum { SUB_FADE_NONE, SUB_FADE_SIMPLE, SUB_FADE_COMPLEX };
enum { SUB_CLIP_NONE, SUB_CLIP_RECT, SUB_CLIP_VECTOR };

struct sub_event {
  int64_t start_ns, end_ns;  // end_ns == INT64_MAX: until the next event (PGS)
  uint64_t source_offset;   // Matroska text identity and ASS ReadOrder tie-breaker.
  int64_t read_order;        // ASS ReadOrder, else physical order (offset or arrival index)
  int32_t layer;
  // Text layout (all in script coordinates, PlayResX x PlayResY).
  int alignment;  // numpad 1..9
  int margin_l, margin_r, margin_v;
  int wrap_style; // 0..3
  bool has_pos;   // \pos or \move: (x, y) is the alignment anchor
  float pos_x, pos_y;
  bool has_move;
  float move_x2, move_y2;
  int32_t move_t1_ms, move_t2_ms;  // relative to start; both 0: whole event
  bool has_org;  // \org: rotation origin (script coordinates)
  float org_x, org_y;
  // \clip / \iclip: a rectangle (x1, y1) .. (x2, y2), or a vector drawing
  // paths[clip_first .. +clip_count] scaled by clip_scale; script coordinates.
  int clip_mode;  // SUB_CLIP_NONE, SUB_CLIP_RECT, SUB_CLIP_VECTOR
  bool clip_inverse;
  float clip_x1, clip_y1, clip_x2, clip_y2, clip_scale;
  uint32_t clip_first, clip_count;
  struct sub_path_op* paths;  // drawing commands of \p runs and the clip
  uint32_t path_count;
  // \t or karaoke: the runs above are the state at start_ns; use
  // sub_event_at for any other time. source is the event's ASS text.
  bool animated;
  bool kerning;  // the script's "Kerning: yes" (libass kerns only then)
  bool bidi_auto;
  char* source;
  uint32_t source_len;
  int32_t style_index;
  int fade_mode;
  // SIMPLE: fade[0] = fade-in ms, fade[1] = fade-out ms.
  // COMPLEX: a1 a2 a3 (ASS alpha 0..255) t1 t2 t3 t4 (ms from start).
  int32_t fade[7];
  struct sub_run* runs;
  uint32_t run_count;
  // PGS
  struct sub_bitmap* bitmaps;
  uint32_t bitmap_count;
  int video_w, video_h;
  bool forced;
};

// A font embedded in an ASS script's [Fonts] section, decoded.
struct sub_embedded_font {
  char name[64];  // the fontname: line (a file name), truncated
  uint8_t* data;
  size_t size;
};

struct sub_track {
  enum sub_codec codec;
  uint64_t track_number;  // Matroska TrackNumber, 0 for a sidecar
  char name[128];         // UTF-8, may be empty
  char language[36];      // full Matroska LanguageBCP47 or Language
  uint8_t role_flags;
  bool truncated_identity;  // never match across sources when true
  bool flag_default, flag_forced, flag_enabled;
  // ASS script info (defaults for SRT/WebVTT: 384 x 288, like FFmpeg's
  // ff_ass_subtitle_header_default).
  int play_res_x, play_res_y;
  // [Script Info] LayoutResX/LayoutResY (0 when absent, always for SRT/WebVTT):
  // the resolution the script was laid out against; libass stretches glyphs
  // horizontally by (frame aspect) / (LayoutRes aspect) when both are given.
  int layout_res_x, layout_res_y;
  int wrap_style;
  bool scaled_border_and_shadow;
  bool kerning;  // [Script Info] Kerning: yes
  struct sub_style* styles;
  uint32_t style_count;
  // [Fonts] of the script header (CodecPrivate or sidecar), owned.
  struct sub_embedded_font* fonts;
  uint32_t font_count;
  // Events sorted by start_ns, then read_order. Guarded by the owner's lock
  // when an indexer thread is still appending.
  struct sub_event* events;
  uint32_t event_count, event_capacity;
  uint64_t parse_failures;  // events or blocks that could not be parsed
  bool complete;            // the indexer has seen every block
  // Private parse state.
  void* state;
};

// Create an empty track. codec_private may be NULL (ASS header for ASS,
// WebVTT header block for WebVTT, nothing for SRT).
struct sub_track* sub_track_create(enum sub_codec codec, const uint8_t* codec_private,
                                   size_t private_size);
void sub_track_destroy(struct sub_track* track);

// Optional, for an unpublished set of Matroska tracks owned by one
// indexing thread. Bind once per newly created, empty track. The same
// counter must outlive all tracks in that set. A failed reservation
// permanently invalidates the set, which must be discarded as a unit.
// Script fonts are accounted separately on transfer to the font index.
struct sub_storage_budget {
  size_t remaining;
  bool exhausted;
};
bool sub_track_bind_storage(struct sub_track* track, struct sub_storage_budget* storage);

// Add one Matroska block. duration_ns < 0 means BlockDuration was absent.
// Returns false when the block could not be parsed (counted in
// parse_failures); the track stays usable.
bool sub_track_add_block(struct sub_track* track, const uint8_t* data, size_t size,
                         int64_t pts_ns, int64_t duration_ns);

// Split form of add_block for a single indexing thread. Prepare decodes
// into private storage while the paint thread can still use the published
// events. Commit under the owner's lock, exactly once (even after a parse
// error), before preparing another block. Commit consumes the event.
struct sub_pending_block {
  struct sub_event event;
  int64_t previous_start_ns;  // PGS only, filled by commit, INT64_MAX if none
  bool replace_pgs;
  bool ok;
};
void sub_track_prepare_block(struct sub_track* track, const uint8_t* data, size_t size,
                             int64_t pts_ns, int64_t duration_ns, struct sub_pending_block* block);
bool sub_track_commit_block(struct sub_track* track, struct sub_pending_block* block);
// Under the same lock as commit. Drop provisional text packets that
// the authoritative scan did not confirm at these physical offsets.
void sub_track_retract_text(struct sub_track* track, const uint64_t* offsets, uint32_t count);

// Parse a whole sidecar file (.srt or .ass/.ssa, UTF-8 with optional BOM,
// or UTF-16 with BOM). Returns NULL when nothing parses.
struct sub_track* sub_track_parse_file(enum sub_codec codec, const uint8_t* data, size_t size);
// Check cancel between script items and cues. A cancelled sidecar is
// discarded as a unit.
struct sub_track* sub_track_parse_file_cancellable(enum sub_codec codec, const uint8_t* data,
                                                   size_t size, const volatile long* cancel);

// Mark an embedded track complete. A final PGS display set can stay open.
void sub_track_finish(struct sub_track* track);

// Indices of events active at time t (start <= t < end), in layer then
// read_order order. Returns the number written (at most capacity).
uint32_t sub_track_active(const struct sub_track* track, int64_t t_ns,
                          uint32_t* indices, uint32_t capacity);

// Start an uncapped reverse walk at the first event starting after t_ns
// (also the start of renderer lookahead). Each previous_active returns an
// active index plus one, or zero. Pass that index as the next upper bound.
uint32_t sub_track_after(const struct sub_track* track, int64_t t_ns);
uint32_t sub_track_previous_active(const struct sub_track* track, int64_t t_ns, uint32_t before);

// The state of an animated event (\t, karaoke) at time t_ns: a new event
// that owns its runs and paths, to be freed with sub_event_free. NULL when
// the event is not animated (use it as is) or out of memory.
struct sub_event* sub_event_at(const struct sub_track* track, const struct sub_event* event,
                               int64_t t_ns);
void sub_event_free(struct sub_event* event);

// The CodecID mapping for Matroska.
enum sub_codec sub_codec_from_matroska(const char* codec_id);

// Structural checks before passing an attachment to the Windows font
// parsers (subtitle/font.wuffs). A pass does not validate glyph programs.
bool sub_font_acceptable(const void* data, size_t size);

// usWeightClass and fsSelection from a font's OS/2 table (os2, size bytes,
// as GDI GetFontData returns it): subtitle/font.wuffs font_gate.os2_style.
// False when the table is shorter than 64 bytes.
bool sub_font_os2_style(const void* os2, size_t size, uint16_t* weight, uint16_t* selection);

#ifdef __cplusplus
}
#endif

#endif
