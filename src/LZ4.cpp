#include "LZ4.h"
#include <cstdint>
#include <cstring>
#include <vector>

// Minimal correct LZ4 block codec (frame-less), compatible with the binary's
// LZ4_compress / LZ4_uncompress usage for chunk payloads.

namespace {

inline uint32_t Rd32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
inline void Wr16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); }
inline uint16_t Rd16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}

inline uint32_t Hash5(const uint8_t* p) {
    return (Rd32(p) * 2654435761u) >> 20;  // 12-bit
}

int CompressBlock(const char* source, char* dest, int isize) {
    const uint8_t* ip = (const uint8_t*)source;
    const uint8_t* const base = ip;
    const uint8_t* const iend = ip + isize;
    const uint8_t* const mflimit = iend - 12;
    const uint8_t* const matchlimit = iend - 5;
    const uint8_t* anchor = ip;
    uint8_t* op = (uint8_t*)dest;

    if (isize < 13) {
        // all literals
        const int run = isize;
        if (run >= 15) {
            *op++ = 0xf0;
            int r = run - 15;
            while (r >= 255) {
                *op++ = 255;
                r -= 255;
            }
            *op++ = (uint8_t)r;
        } else {
            *op++ = (uint8_t)(run << 4);
        }
        std::memcpy(op, source, (size_t)run);
        return (int)((op + run) - (uint8_t*)dest);
    }

    // 4k hash table of offsets from base (0xFFFF = empty)
    std::vector<uint16_t> table(4096, 0xFFFF);

    ip++;  // skip first byte so ref can be behind
    for (;;) {
        // find match
        const uint8_t* ref = nullptr;
        const uint8_t* forward = ip;
        int step = 1;
        int searchMatchNb = (1 << 6) + 3;
        for (;;) {
            ip = forward;
            forward += step;
            step = searchMatchNb++ >> 6;
            if (forward > mflimit) goto _last_literals;

            const uint32_t h = Hash5(ip);
            const uint16_t off = table[h];
            table[h] = (uint16_t)(ip - base);
            if (off == 0xFFFF) continue;
            ref = base + off;
            if (ref >= ip) continue;
            if ((ip - ref) >= 65536) continue;
            if (Rd32(ref) == Rd32(ip)) break;
        }

        // catch up
        while (ip > anchor && ref > base && ip[-1] == ref[-1]) {
            --ip;
            --ref;
        }

        // encode literals
        {
            const int litLen = (int)(ip - anchor);
            uint8_t* token = op++;
            if (litLen >= 15) {
                *token = 0xf0;
                int len = litLen - 15;
                while (len >= 255) {
                    *op++ = 255;
                    len -= 255;
                }
                *op++ = (uint8_t)len;
            } else {
                *token = (uint8_t)(litLen << 4);
            }
            std::memcpy(op, anchor, (size_t)litLen);
            op += litLen;

            // encode matches in a chain
            for (;;) {
                Wr16(op, (uint16_t)(ip - ref));
                op += 2;

                // match length (beyond the 4 already matched)
                ip += 4;
                ref += 4;
                const uint8_t* matchStart = ip;
                while (ip < matchlimit && *ip == *ref) {
                    ++ip;
                    ++ref;
                }
                const int matchLen = (int)(ip - matchStart);  // extra beyond 4
                if (matchLen >= 15) {
                    *token = (uint8_t)(*token | 15);
                    int len = matchLen - 15;
                    while (len >= 255) {
                        *op++ = 255;
                        len -= 255;
                    }
                    *op++ = (uint8_t)len;
                } else {
                    *token = (uint8_t)(*token | matchLen);
                }

                anchor = ip;
                if (ip > mflimit) goto _last_literals;

                // try immediate next match
                table[Hash5(ip - 2)] = (uint16_t)(ip - 2 - base);
                const uint32_t h = Hash5(ip);
                const uint16_t off = table[h];
                table[h] = (uint16_t)(ip - base);
                if (off == 0xFFFF) break;
                ref = base + off;
                if (ref >= ip || (ip - ref) >= 65536 || Rd32(ref) != Rd32(ip)) break;
                token = op++;
                *token = 0;
            }
            ip++;
        }
    }

_last_literals:
    {
        const int run = (int)(iend - anchor);
        if (run >= 15) {
            *op++ = 0xf0;
            int r = run - 15;
            while (r >= 255) {
                *op++ = 255;
                r -= 255;
            }
            *op++ = (uint8_t)r;
        } else {
            *op++ = (uint8_t)(run << 4);
        }
        std::memcpy(op, anchor, (size_t)run);
        op += run;
        return (int)(op - (uint8_t*)dest);
    }
}

}  // namespace

int LZ4CompressBound(int isize) {
    if (isize < 0) return 0;
    return isize + 0x10 + isize / 0xff;
}

int LZ4Compress(const char* source, char* dest, int isize) {
    if (!source || !dest || isize <= 0) return 0;
    return CompressBlock(source, dest, isize);
}

int LZ4Uncompress(const char* source, char* dest, int osize) {
    if (!source || !dest || osize <= 0) return -1;
    const uint8_t* ip = (const uint8_t*)source;
    uint8_t* op = (uint8_t*)dest;
    uint8_t* const oend = op + osize;
    for (;;) {
        const uint8_t token = *ip++;
        size_t length = token >> 4;
        if (length == 15) {
            uint8_t s;
            do {
                s = *ip++;
                length += s;
            } while (s == 255);
        }
        if ((size_t)(oend - op) < length) return -(int)(ip - (const uint8_t*)source);
        std::memcpy(op, ip, length);
        ip += length;
        op += length;
        if (op == oend) break;
        const uint8_t* ref = op - Rd16(ip);
        ip += 2;
        if (ref < (uint8_t*)dest) return -(int)(ip - (const uint8_t*)source);
        length = token & 15;
        if (length == 15) {
            uint8_t s;
            do {
                s = *ip++;
                length += s;
            } while (s == 255);
        }
        length += 4;
        if ((size_t)(oend - op) < length) return -(int)(ip - (const uint8_t*)source);
        for (size_t i = 0; i < length; ++i) op[i] = ref[i];
        op += length;
    }
    return (int)(ip - (const uint8_t*)source);
}
