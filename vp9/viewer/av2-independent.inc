// Shared by the scheduler and AV2 host. Index entries nominate work only.
// Each worker checks every packet, and publication stops at a failed group.
#ifdef AV2_GROUP_PAYLOAD
static bool video_av2_group_unit(const struct av2_carrier* ix, const uint8_t* bytes,
                                 size_t size, bool first) {
  const struct ac_index* index = (const struct ac_index*)ix;
  if (!ix || !index->group_length || !bytes || !size || size > ix->packet_bytes) return false;
  wuffs_base__slice_u8 src = wuffs_base__make_slice_u8((uint8_t*)bytes,size);
  wuffs_av2__transport t;
  if (wuffs_av2__transport__initialize(&t,sizeof t,WUFFS_VERSION,0).repr ||
      !wuffs_av2__transport__group_unit(&t,src,first)) return false;
  if (!first) return true;
  wuffs_base__slice_u8 header = ac_group_header(src);
  return header.len == index->group_length &&
         !memcmp(header.ptr,index->group_sequence,header.len);
}

static bool video_av2_group_drained(const wuffs_av2__decoder* d) {
  return wuffs_av2__decoder__group_drained(d);
}
#else
static bool video_av2_independent(const struct av2_carrier* ix, uint32_t first_ordinal) {
  // ac_order already rejects presentation intervals crossing an anchor.
  // Leave description-dependent ISO timing and reordered input serial.
  if (!ix || ix->layered || !ix->rows || !ix->display_ordinal || first_ordinal >= ix->count ||
      ix->reordered || (ix->kind != AV2_MKV && ix->kind != AV2_IVF &&
      ix->kind != AV2_OBU && ix->kind != AV2_LE32)) return false;
  const struct av2_event* row = &ix->rows[first_ordinal];
  return row->sync && row->anchor == first_ordinal &&
         row->decode_ordinal == first_ordinal && ix->display_ordinal[first_ordinal] == first_ordinal;
}
#endif
