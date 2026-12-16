#ifndef MOONSHOT_COLOR_MATRIX_H
#define MOONSHOT_COLOR_MATRIX_H

#include <stdbool.h>
#include <stdint.h>

struct matrix {
  int y, y_offset, red, green_cb, green_cr, blue;
};

static struct matrix color_matrix(uint32_t space, bool full) {
  switch (space) {
    case 2:  // BT.709
      return full ? (struct matrix){256, 0, 403, -48, -120, 475}
                  : (struct matrix){298, 16, 459, -55, -136, 541};
    case 4:  // SMPTE 240M
      return full ? (struct matrix){256, 0, 403, -58, -122, 467}
                  : (struct matrix){298, 16, 459, -66, -139, 532};
    case 5:  // BT.2020 nonconstant luminance
      return full ? (struct matrix){256, 0, 377, -42, -146, 482}
                  : (struct matrix){298, 16, 430, -48, -167, 548};
    default:  // BT.601 / SMPTE 170M, also used for unspecified color space.
      return full ? (struct matrix){256, 0, 359, -88, -183, 454}
                  : (struct matrix){298, 16, 409, -100, -208, 516};
  }
}

#endif
