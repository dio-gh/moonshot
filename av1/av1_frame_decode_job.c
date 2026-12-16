#include "av1_frame_decode_job.h"

const char* av1_frame_decode_job_workbuf_len(av1_frame_decode_job* job, uint64_t* size) {
  uint32_t type = wuffs_av1__frame_prefix__frame_type(job->snapshot);
  if (av1_coded_intra(type)) {
    wuffs_base__status status = wuffs_av1__frame_prefix__prepare_key(job->snapshot, job->input);
    if (status.repr) {
      return status.repr;
    }
    *size = wuffs_av1__frame_prefix__key_cell_workbuf_len(job->snapshot);
  } else if (av1_coded_inter(type)) {
    *size = wuffs_av1__frame_prefix__inter_cell_workbuf_len(job->snapshot);
  } else {
    return wuffs_av1__error__unsupported_av1_feature;
  }
  return NULL;
}

const char* av1_frame_decode_job_bind(
    av1_frame_decode_job* job, const av1_frame_decode_reference surfaces[AV1_FRAME_SURFACES]) {
  wuffs_av1__frame_prefix* reader = job->snapshot;
  wuffs_base__status status;
  const int primary = job->event->primary_surface;
  wuffs_base__slice_u8 context = primary < 0
                                    ? wuffs_base__make_slice_u8(NULL, 0)
                                    : surfaces[primary].entropy;
  status = wuffs_av1__frame_prefix__load_decode_entropy(reader, context);
  if (status.repr) {
    return status.repr;
  }
  for (uint32_t slot = 0; slot < AV1_FRAME_SLOTS; slot++) {
    const int surface = job->event->references[slot];
    if (surface >= 0) {
      const av1_frame_decode_reference* reference = &surfaces[surface];
      wuffs_av1__frame_prefix__bind_inter_reference_picture(
          reader, slot, reference->pixel_offset, reference->motion_offset,
          reference->saved_altref_hint);
    }
  }
  return NULL;
}

const char* av1_frame_decode_job_run(
    av1_frame_decode_job* job, wuffs_base__slice_u8 work,
    wuffs_base__slice_u8 pixels, wuffs_base__slice_u8 motion,
    const av1_frame_decode_reference surfaces[AV1_FRAME_SURFACES]) {
  if (job->event->state != AV1_FRAME_RUNNING) {
    return wuffs_base__error__bad_argument;
  }
  wuffs_av1__frame_prefix* reader = job->snapshot;
  wuffs_base__status status;
  switch (wuffs_av1__frame_prefix__frame_type(reader)) {
    case FRAME_KEY:
    case FRAME_INTRA_ONLY:
      status = wuffs_av1__frame_prefix__decode_key_to_cell(reader, job->input, job->dst, work);
      if (!status.repr) {
        status = wuffs_av1__frame_prefix__save_key_motion(reader, job->motion, work);
      }
      break;
    case FRAME_INTER:
    case FRAME_SWITCH: {
      const char* error = av1_frame_decode_job_bind(job, surfaces);
      if (error) {
        return error;
      }
      status = wuffs_av1__frame_prefix__decode_inter_to_cell(
          reader, job->input, job->dst, work, pixels, motion, job->motion);
      break;
    }
    default:
      return wuffs_av1__error__unsupported_av1_feature;
  }
  if (status.repr) {
    return status.repr;
  }
  return wuffs_av1__frame_prefix__save_decode_entropy(reader, job->entropy).repr;
}
