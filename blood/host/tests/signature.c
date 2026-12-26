// The signature of a tone that comes and goes: its peaks in the right band, and a header whose
// size and checksum fit, as Shazam refuses one that doesn't.
#include "../host.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    enum { N = 48000 };
    static float s[N];
    for (int i = 0; i < N; i++) s[i] = i / 4000 % 2 ? 0 : 0.5f * sinf((float)(2 * M_PI * 1000 * i / 16000));
    size_t n = 0;
    uint8_t *b = shazam_signature(s, N, &n);
    uint32_t size, crc, band, len, sum = ~0u;
    memcpy(&crc, b + 4, 4); memcpy(&size, b + 8, 4);
    assert(size == n - 48 && !memcmp(b + 8, b + 52, 4));
    for (size_t i = 8; i < n; i++) { sum ^= b[i]; for (int k = 0; k < 8; k++) sum = sum >> 1 ^ (sum & 1 ? 0xEDB88320u : 0); }
    assert(crc == ~sum);
    int seen = 0;
    for (size_t at = 56; at < n; at += 8 + (len + 3) / 4 * 4) {
        memcpy(&band, b + at, 4); memcpy(&len, b + at + 4, 4);
        if (band != 0x60030041) continue; // 520 to 1450 Hz
        uint16_t place;
        memcpy(&place, b + at + 8 + 3, 2);
        assert(fabs(place * 8000.0 / 1024 / 64 - 1000) < 10);
        seen = 1;
    }
    assert(seen);
    free(b);
    puts("signature: a 1 kHz tone is found at 1 kHz, and the header fits");
}
