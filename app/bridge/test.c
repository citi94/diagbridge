/* Self-check of the FTDI-specific logic (no cable needed): make test */
#define HEXCAN_TEST
#include "hexcand.c"
#include "ftdi.h"
#include <assert.h>

int main(void) {
    /* Divisors as programmed by FTDI's own driver for FT232BM/R. */
    assert(ftdi_divisor(9600) == 0x4138);
    assert(ftdi_divisor(10400) == 0x4120);   /* K-line */
    assert(ftdi_divisor(115200) == 0x001A);  /* 26 */
    assert(ftdi_divisor(3000000) == 0);
    assert(ftdi_divisor(2000000) == 1);
    assert(ftdi_divisor(300) == 0x2710);     /* 10000 */

    /* Two 64-byte packets + a short one: each starts with modem, line status. */
    uint8_t in[64 + 64 + 5], out[sizeof in], m = 0, l = 0;
    for (size_t i = 0; i < sizeof in; i++) in[i] = (uint8_t)i;
    in[128] = 0xF1; in[129] = 0x60;
    size_t n = strip_status(in, sizeof in, 64, out, &m, &l);
    assert(n == 62 + 62 + 3);
    assert(out[0] == 2 && out[61] == 63 && out[62] == 66 && out[124] == 130);
    assert(m == 0xF1 && l == 0x60);
    assert(strip_status(in, 2, 64, out, &m, &l) == 0);   /* status-only packet */
    puts("ok");
    return 0;
}
