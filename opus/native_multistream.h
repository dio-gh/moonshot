#ifndef MOONSHOT_NATIVE_MULTISTREAM_H
#define MOONSHOT_NATIVE_MULTISTREAM_H

// Host storage and dispatch for the generated Wuffs multistream and decoder.
// Include after the Wuffs implementation.
#include <stdlib.h>

#include "opus_pcm.h"

struct native_multistream {
  wuffs_opus__multistream layout;
  wuffs_opus__decoder* streams[255];
  int16_t* pcm;
  uint8_t* projection;
  uint8_t* subpacket;
  size_t subpacket_capacity;
  uint32_t samples;
  uint32_t final_range;
};

static void native_multistream_free(struct native_multistream* ms) {
  for (size_t i = 0; i < sizeof ms->streams / sizeof ms->streams[0]; ++i) {
    free(ms->streams[i]);
  }
  free(ms->pcm);
  free(ms->projection);
  free(ms->subpacket);
}

static const char* native_multistream_configure(struct native_multistream* ms,
                                                const uint8_t* codec_private,
                                                size_t codec_private_len) {
  wuffs_base__status status = wuffs_opus__multistream__initialize(
      &ms->layout, sizeof ms->layout, WUFFS_VERSION, 0);
  if (!status.repr) {
    status = wuffs_opus__multistream__configure(
        &ms->layout,
        wuffs_base__make_slice_u8((uint8_t*)codec_private, codec_private_len));
  }
  if (status.repr) {
    return wuffs_base__status__message(&status);
  }
  uint32_t channels = wuffs_opus__multistream__channels(&ms->layout);
  uint32_t streams = wuffs_opus__multistream__streams(&ms->layout);
  ms->pcm =
      malloc((size_t)channels * OPUS_PLAY_MAX_PACKET_FRAMES * sizeof *ms->pcm);
  if (!ms->pcm) {
    return "cannot allocate multistream Opus PCM";
  }
  if (wuffs_opus__multistream__mapping_family(&ms->layout) == 3) {
    ms->projection = malloc((size_t)channels * OPUS_PLAY_MAX_PACKET_FRAMES * 8);
    if (!ms->projection) {
      return "cannot allocate Opus projection workspace";
    }
  }
  for (uint32_t i = 0; i < streams; ++i) {
    ms->streams[i] = wuffs_opus__decoder__alloc();
    if (!ms->streams[i]) {
      return "cannot allocate Opus substream decoder";
    }
    uint8_t head[19];
    wuffs_base__slice_u8 config = wuffs_base__make_slice_u8(head, sizeof head);
    status = wuffs_opus__multistream__stream_head(&ms->layout, i, config);
    if (!status.repr) {
      status = wuffs_opus__decoder__configure(ms->streams[i], config);
    }
    if (status.repr) {
      return wuffs_base__status__message(&status);
    }
  }
  return NULL;
}

static const char* native_multistream_decode(struct native_multistream* ms,
                                             const uint8_t* data,
                                             size_t size) {
  ms->samples = 0;
  ms->final_range = 0;
  wuffs_base__slice_u8 input = wuffs_base__make_slice_u8((uint8_t*)data, size);
  wuffs_base__status status =
      wuffs_opus__multistream__scan_packet(&ms->layout, input);
  if (status.repr) {
    return wuffs_base__status__message(&status);
  }
  uint32_t frames = wuffs_opus__multistream__samples_per_packet(&ms->layout);
  uint32_t channels = wuffs_opus__multistream__channels(&ms->layout);
  uint32_t streams = wuffs_opus__multistream__streams(&ms->layout);
  wuffs_base__slice_u8 output = wuffs_base__make_slice_u8(
      (uint8_t*)ms->pcm, (size_t)frames * channels * sizeof *ms->pcm);
  wuffs_base__slice_u8 projection = wuffs_base__make_slice_u8(
      ms->projection, ms->projection ? (size_t)frames * channels * 8 : 0);
  status = ms->projection
      ? wuffs_opus__multistream__clear_projection(&ms->layout, projection)
      : wuffs_opus__multistream__clear_pcm(&ms->layout, output);
  if (status.repr) {
    return wuffs_base__status__message(&status);
  }
  uint8_t pcm[4 * OPUS_PLAY_MAX_PACKET_FRAMES];
  for (uint32_t i = 0; i < streams; ++i) {
    uint64_t len = wuffs_opus__multistream__stream_packet_len(&ms->layout, i);
    if (!len || len > size) {
      return "invalid rebuilt Opus subpacket length";
    }
    wuffs_base__slice_u8 subpacket;
    if (i + 1 == streams) {
      // The final ordinary subpacket occupies the scanner-validated suffix.
      subpacket = wuffs_base__make_slice_u8((uint8_t*)data + size - (size_t)len,
                                            (size_t)len);
    } else {
      if (len > ms->subpacket_capacity) {
        uint8_t* memory = realloc(ms->subpacket, (size_t)len);
        if (!memory) {
          return "cannot allocate Opus subpacket workspace";
        }
        ms->subpacket = memory;
        ms->subpacket_capacity = (size_t)len;
      }
      subpacket = wuffs_base__make_slice_u8(ms->subpacket, (size_t)len);
      status = wuffs_opus__multistream__write_stream_packet(&ms->layout, i,
                                                            input, subpacket);
      if (status.repr) {
        return wuffs_base__status__message(&status);
      }
    }
    wuffs_opus__decoder* stream = ms->streams[i];
    wuffs_base__slice_u8 scratch = wuffs_base__make_slice_u8(
        pcm, (size_t)frames * wuffs_opus__decoder__channels(stream) * 2);
    status = wuffs_opus__decoder__decode(stream, subpacket, scratch);
    if (status.repr) {
      return wuffs_base__status__message(&status);
    }
    if (wuffs_opus__decoder__decoded_samples(stream) != frames) {
      return "Opus substream returned an unexpected sample count";
    }
    status = ms->projection
        ? wuffs_opus__multistream__route_projection(
              &ms->layout, i, scratch, projection)
        : wuffs_opus__multistream__route_pcm(&ms->layout, i, scratch, output);
    if (status.repr) {
      return wuffs_base__status__message(&status);
    }
    ms->final_range ^= wuffs_opus__decoder__final_range(stream);
  }
  if (ms->projection) {
    status = wuffs_opus__multistream__finish_projection(
        &ms->layout, projection, output);
    if (status.repr) {
      return wuffs_base__status__message(&status);
    }
  }
  ms->samples = frames;
  return NULL;
}

#endif
