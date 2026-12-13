#ifndef HEXCAN_FTDI_H
#define HEXCAN_FTDI_H
#include <stdint.h>
/* FT232BM/R baud divisor, same rounding as FTDI/libftdi. Returns value | index<<16. */
static inline uint32_t ftdi_divisor(uint32_t baud) {
    static const uint8_t frac[8] = {0, 3, 2, 4, 1, 5, 6, 7};
    if (baud >= 3000000) return 0;          /* 3 Mbaud */
    if (baud >= 2000000) return 1;          /* 2 Mbaud */
    uint32_t div8 = (uint32_t)((48000000ull + baud) / (2ull * baud));   /* 24 MHz / baud, rounded, in 1/8 units */
    if (div8 < 16) div8 = 16;
    if (div8 > 0x1FFFF) div8 = 0x1FFFF;
    uint32_t enc = (div8 >> 3) | (uint32_t)frac[div8 & 7] << 14;
    if (enc == 1) enc = 0;
    return enc;
}
#endif
