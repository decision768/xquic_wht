#ifndef NETINS_UDP_CLI_H
#define NETINS_UDP_CLI_H

#include <stdint.h>

/* Decimal seconds, with up to six fractional digits; no rounding or locale. */
static inline int
netins_udp_parse_seconds_us(const char *text, uint64_t *out)
{
    uint64_t seconds = 0, fraction = 0, scale = 100000;
    const char *p = text;
    if (!p || *p < '0' || *p > '9') { return -1; }
    while (*p >= '0' && *p <= '9') {
        unsigned digit = (unsigned)(*p++ - '0');
        if (seconds > (UINT64_MAX - digit) / 10) { return -1; }
        seconds = seconds * 10 + digit;
    }
    if (*p == '.') {
        ++p;
        if (*p < '0' || *p > '9') { return -1; }
        while (*p >= '0' && *p <= '9') {
            if (!scale) { return -1; }
            fraction += (uint64_t)(*p++ - '0') * scale;
            scale /= 10;
        }
    }
    if (*p || seconds > (UINT64_MAX - fraction) / 1000000) { return -1; }
    uint64_t value = seconds * 1000000 + fraction;
    if (!value) { return -1; }
    *out = value;
    return 0;
}

#endif
