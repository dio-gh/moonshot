// Included by av1_temporal.c only for the ordered Win64 viewer.
// The decoder owns one address reservation until retirement. The UI can
// keep individual cells alive across retirement without retaining the
// decoder, its motion bank, or any of the unpinned picture pages.
enum {
  AV1_MAX_PINS = AV1_PLAY_QUEUE_SLOTS + 3,  // Current, previous and one spare.
  AV1_LOAN_CELLS = SEQUENCE_PICTURES + AV1_MAX_PINS,
};

struct av1_pixel_cell {
  struct av1_pixel_loans* loans;
  uint8_t* samples;
  unsigned pins;
};

struct av1_pixel_loans {
  SRWLOCK lock;
  struct av1_pixel_cell cells[AV1_LOAN_CELLS];
  uint32_t width, height;
  size_t stride;
  unsigned committed;
  unsigned low_use;
  unsigned pins;
  bool retired;
};

static __declspec(thread) bool av1_loans_enabled;
static __declspec(thread) struct av1_pixel_cell* av1_offered;

void av1_play_enable_loans(void) {
  av1_loans_enabled = true;
}

static void av1_free_loans(struct av1_pixel_loans* loans) {
  VirtualFree(loans->cells[0].samples, 0, MEM_RELEASE);
  free(loans);
}

// All readers of the bank as a whole have joined. Each cell starts on
// its own page, so disjoint pages can now be discarded independently.
static void av1_retire_loans(struct av1_pixel_loans* loans) {
  AcquireSRWLockExclusive(&loans->lock);
  loans->retired = true;
  bool done = !loans->pins;
  if (!done) {
    for (unsigned i = 0; i < loans->committed; ++i) {
      if (!loans->cells[i].pins)
        VirtualFree(loans->cells[i].samples, loans->stride, MEM_DECOMMIT);
    }
  }
  ReleaseSRWLockExclusive(&loans->lock);
  if (done) av1_free_loans(loans);
}

static void av1_unpin(void* owner) {
  struct av1_pixel_cell* cell = owner;
  struct av1_pixel_loans* loans = cell->loans;
  AcquireSRWLockExclusive(&loans->lock);
  --cell->pins;
  --loans->pins;
  bool done = loans->retired && !loans->pins;
  if (!done && loans->retired && !cell->pins)
    VirtualFree(cell->samples, loans->stride, MEM_DECOMMIT);
  ReleaseSRWLockExclusive(&loans->lock);
  if (done) av1_free_loans(loans);
}

// Only the coordinator grows the committed prefix. A pin reserves enough
// room for all eight future references and a writer even if subsequent
// hidden pictures keep every pin live. Decline the pin on memory pressure.
static bool av1_commit_cells(struct av1_pixel_loans* loans, unsigned count) {
  if (count <= loans->committed) return true;
  if (count > AV1_LOAN_CELLS ||
      !VirtualAlloc(loans->cells[loans->committed].samples,
                    (count - loans->committed) * loans->stride,
                    MEM_COMMIT, PAGE_READWRITE)) return false;
  loans->committed = count;
  return true;
}

bool av1_play_pin(const uint8_t* samples, void** owner, void (**release)(void*)) {
  struct av1_pixel_cell* cell = av1_offered;
  if (!cell || samples != cell->samples || !owner || !release) return false;
  struct av1_pixel_loans* loans = cell->loans;
  AcquireSRWLockExclusive(&loans->lock);
  bool ok = loans->pins < AV1_MAX_PINS &&
            av1_commit_cells(loans, SEQUENCE_PICTURES + loans->pins + 1);
  if (ok) {
    ++loans->pins;
    ++cell->pins;
    *owner = cell;
    *release = av1_unpin;
  }
  ReleaseSRWLockExclusive(&loans->lock);
  return ok;
}

static void av1_start_loans(picture_bank* bank, size_t size, uint32_t width, uint32_t height) {
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  size_t mask = info.dwPageSize - 1;
  if (size > SIZE_MAX / AV1_LOAN_CELLS - mask) return;
  size_t stride = (size + mask) & ~mask;
  struct av1_pixel_loans* loans = calloc(1, sizeof *loans);
  if (!loans) return;
  uint8_t* base = VirtualAlloc(NULL, stride * AV1_LOAN_CELLS, MEM_RESERVE, PAGE_READWRITE);
  if (!base) {
    free(loans);
    return;
  }
  InitializeSRWLock(&loans->lock);
  for (unsigned i = 0; i < AV1_LOAN_CELLS; ++i) {
    loans->cells[i].loans = loans;
    loans->cells[i].samples = base + stride * i;
  }
  loans->width = width;
  loans->height = height;
  loans->stride = stride;
  bank->buffer.data = base;
  bank->stride = stride;
  bank->loans = loans;
}

// A geometry change ends the optimization for this decoder. Rebind only
// live logical pictures in an ordinary bank. Pinned old addresses never
// move, and motion offsets always use the original logical indices.
static bool av1_leave_loans(sequence_host* host, int index, size_t size) {
  picture_bank* old = &host->pixels;
  picture_bank next = {.stride = size};
  size_t cells = (size_t)index + 1;
  for (size_t i = 0; i < SEQUENCE_PICTURES; ++i) {
    if (!host->pictures[i].bindings) continue;
    if (i >= cells) cells = i + 1;
    next.lengths[i] = old->lengths[i];
    if (next.stride < next.lengths[i]) next.stride = next.lengths[i];
  }
  if (next.stride > SIZE_MAX / cells ||
      !grow_picture_bank(&next, cells * next.stride, next.stride, SEQUENCE_PICTURES)) return false;
  for (int i = 0; i < SEQUENCE_PICTURES; ++i) {
    if (next.lengths[i])
      memcpy(picture_bytes(&next, i).ptr, picture_bytes(old, i).ptr, next.lengths[i]);
  }
  release_picture_bank(old);
  *old = next;
  return true;
}

static bool av1_reserve_clean(sequence_host* host, int index, size_t size,
                              uint32_t width, uint32_t height, uint32_t depth, uint32_t layout) {
  picture_bank* bank = &host->pixels;
  if (!bank->buffer.data && av1_loans_enabled && !host->frames &&
      depth == 8 && layout == 0 && (uint64_t)width * height > 4096 * 2160) {
    av1_start_loans(bank, size, width, height);
  }
  struct av1_pixel_loans* loans = bank->loans;
  if (loans && (depth != 8 || layout != 0 || width != loans->width || height != loans->height)) {
    if (!av1_leave_loans(host, index, size)) return false;
    loans = NULL;
  }
  if (!loans) return reserve_picture(host, bank, index, size);

  // Only this thread can add pins. Once sampled, the exclusion set can
  // only shrink until the next display callback.
  _Static_assert(AV1_LOAN_CELLS < 64, "AV1 pin mask must have room for a writer");
  uint64_t busy = 0;
  for (unsigned i = 0; i < SEQUENCE_PICTURES; ++i) {
    if (host->pictures[i].bindings) busy |= UINT64_C(1) << bank->physical[i];
  }
  AcquireSRWLockShared(&loans->lock);
  unsigned pins = loans->pins;
  for (unsigned i = 0; i < loans->committed; ++i) {
    if (loans->cells[i].pins) busy |= UINT64_C(1) << i;
  }
  ReleaseSRWLockShared(&loans->lock);
  // After sustained contraction return the unused high pages, outside
  // the lock. Only this coordinator can add pins. All tile jobs have
  // joined, and a live high reference or pin keeps its entire prefix.
  // Preserve all reference cells and a writer even for duplicate pins.
  if (pins > 16 || loans->committed <= SEQUENCE_PICTURES + 24) {
    loans->low_use = 0;
  } else if (++loans->low_use >= 256) {
    unsigned keep = loans->committed;
    while (keep > SEQUENCE_PICTURES + 20 && !(busy & (UINT64_C(1) << (keep - 1)))) --keep;
    if (keep < loans->committed && VirtualFree(loans->cells[keep].samples,
        (loans->committed - keep) * loans->stride, MEM_DECOMMIT)) {
      loans->committed = keep;
    }
    loans->low_use = 0;
  }
  unsigned physical = 0;
  while (busy & (UINT64_C(1) << physical)) ++physical;
  if (size > bank->stride || !av1_commit_cells(loans, physical + 1)) return false;
  bank->buffer.capacity = loans->committed * bank->stride;
  bank->physical[index] = (uint8_t)physical;
  bank->lengths[index] = size;
  if (host->displayed_surface == 1u + (unsigned)index) host->displayed_surface = 0;
  return true;
}
